/* P-MEM host census: LD_PRELOAD that routes every malloc-family and anonymous-mmap call of a process (executable and every shared object, the
 * way the PS5 build routes the compositor and the instrumented Mesa DSOs) through the shared census core (common/census/ps5wl_census.c).
 *
 *   LD_PRELOAD=pmem_census_preload.so PMEM_CENSUS_OUT=file [PMEM_CENSUS_TOP=16] [PMEM_CENSUS_INTERVAL_MS=0]
 *
 * A report (totals, size classes, top sites by live bytes / growth / churn, the vm_map entry census of /proc/self/maps and glibc's own mallinfo2)
 * is appended to the file on SIGUSR1, every PMEM_CENSUS_INTERVAL_MS when set, and at exit. Call sites are three return addresses from backtrace()
 * (the PS5 build walks frame pointers instead; same core). Nothing is printed from the hooks. */
#define _GNU_SOURCE
#include "../../common/census/ps5wl_census.h"
#include "../../common/census/ps5wl_vmcensus.h"

#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <malloc.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static void *(*r_malloc)(size_t), *(*r_calloc)(size_t, size_t), *(*r_realloc)(void *, size_t), *(*r_memalign)(size_t, size_t);
static void *(*r_mmap)(void *, size_t, int, int, int, off_t);
static void (*r_free)(void *);
static int (*r_posix_memalign)(void **, size_t, size_t), (*r_munmap)(void *, size_t);
static size_t (*r_usable)(void *);
static volatile int state;           /* 0 none, 1 initialising, 2 ready */
static __thread int busy;
static char boot[1 << 16];
static size_t boot_used;

static void *bootalloc(size_t n)
{
    n = (n + 15) & ~(size_t)15;
    if (boot_used + n > sizeof(boot)) abort();
    void *p = boot + boot_used;
    boot_used += n;
    return p;
}
static int in_boot(const void *p) { return (const char *)p >= boot && (const char *)p < boot + sizeof(boot); }

static void init(void)
{
    if (state) return;
    state = 1;
    r_malloc = dlsym(RTLD_NEXT, "malloc"); r_calloc = dlsym(RTLD_NEXT, "calloc"); r_realloc = dlsym(RTLD_NEXT, "realloc");
    r_free = dlsym(RTLD_NEXT, "free"); r_memalign = dlsym(RTLD_NEXT, "memalign"); r_posix_memalign = dlsym(RTLD_NEXT, "posix_memalign");
    r_mmap = dlsym(RTLD_NEXT, "mmap"); r_munmap = dlsym(RTLD_NEXT, "munmap"); r_usable = dlsym(RTLD_NEXT, "malloc_usable_size");
    state = 2;
}

extern const char __ehdr_start;
extern char _end;

/* pcs of the allocation site: the first three return addresses outside this preload (the hook's own frames are skipped) */
static void sites(uintptr_t pcs[PS5WL_CENSUS_DEPTH])
{
    void *f[PS5WL_CENSUS_DEPTH + 8];
    const int n = backtrace(f, PS5WL_CENSUS_DEPTH + 8);
    int k = 0;
    while (k < n && (const char *)f[k] >= &__ehdr_start && (const char *)f[k] < &_end) ++k;
    for (int i = 0; i < PS5WL_CENSUS_DEPTH; ++i) pcs[i] = k + i < n ? (uintptr_t)f[k + i] : 0;
}

static void note_alloc(void *p, size_t req)
{
    if (!p || busy || state != 2) return;
    busy = 1;
    uintptr_t pcs[PS5WL_CENSUS_DEPTH];
    sites(pcs);
    ps5wl_census_alloc(p, r_usable ? r_usable(p) : req, pcs);
    busy = 0;
}

void *malloc(size_t n)
{
    if (!state) init();
    if (state != 2) return bootalloc(n);
    void *p = r_malloc(n);
    note_alloc(p, n);
    return p;
}
void *calloc(size_t a, size_t b)
{
    if (state != 2) { if (!state) init(); if (state != 2) return bootalloc(a * b); }
    void *p = r_calloc(a, b);
    note_alloc(p, a * b);
    return p;
}
void *realloc(void *q, size_t n)
{
    if (!state) init();
    if (q && in_boot(q)) { void *p = malloc(n); if (p) memcpy(p, q, n); return p; }
    if (q && !busy) ps5wl_census_free(q);
    void *p = r_realloc(q, n);
    if (!p && q && n && !busy) {       /* failed resize: q is still live */
        uintptr_t pcs[PS5WL_CENSUS_DEPTH] = {0};
        ps5wl_census_alloc(q, r_usable ? r_usable(q) : 0, pcs);
    }
    note_alloc(p, n);
    return p;
}
void free(void *p)
{
    if (!p || in_boot(p)) return;
    if (state != 2) return;
    if (!busy) ps5wl_census_free(p);
    r_free(p);
}
void *memalign(size_t a, size_t n)
{
    if (!state) init();
    if (state != 2) return bootalloc(n);
    void *p = r_memalign(a, n);
    note_alloc(p, n);
    return p;
}
int posix_memalign(void **o, size_t a, size_t n)
{
    if (!state) init();
    if (state != 2) { *o = bootalloc(n); return 0; }
    int rc = r_posix_memalign(o, a, n);
    if (!rc) note_alloc(*o, n);
    return rc;
}
void *aligned_alloc(size_t a, size_t n) { return memalign(a, n); }

void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
    if (!state) init();
    void *p = r_mmap(addr, len, prot, flags, fd, off);
    if (p != MAP_FAILED && state == 2 && !busy) {
        busy = 1;
        uintptr_t pcs[PS5WL_CENSUS_DEPTH];
        sites(pcs);
        if (flags & MAP_FIXED) ps5wl_census_unmap(p, len);
        if (flags & MAP_ANONYMOUS) ps5wl_census_map(p, len, pcs);
        busy = 0;
    }
    return p;
}
int munmap(void *addr, size_t len)
{
    if (!state) init();
    int rc = r_munmap(addr, len);
    if (!rc && state == 2 && !busy) ps5wl_census_unmap(addr, len);
    return rc;
}

/* ---- report ---- */

static FILE *out_file;
static void emit(void *ctx, const char *line) { fprintf((FILE *)ctx, "%s\n", line); }

static int resolve(void *ctx, uintptr_t pc, char *out, size_t n)
{
    (void)ctx;
    Dl_info d;
    if (!dladdr((void *)pc, &d) || !d.dli_fname) return 0;
    const char *base = strrchr(d.dli_fname, '/');
    base = base ? base + 1 : d.dli_fname;
    if (d.dli_sname)
        snprintf(out, n, "%s+0x%lx(%s)", base, (unsigned long)(pc - (uintptr_t)d.dli_fbase), d.dli_sname);
    else
        snprintf(out, n, "%s+0x%lx", base, (unsigned long)(pc - (uintptr_t)d.dli_fbase));
    return 1;
}

static size_t read_maps(struct ps5wl_vm_entry *e, size_t cap)
{
    FILE *f = fopen("/proc/self/maps", "r");
    size_t n = 0;
    if (!f) return 0;
    char line[600];
    while (n < cap && fgets(line, sizeof(line), f)) {
        unsigned long long a, b, off;
        char perms[8], path[400] = "";
        if (sscanf(line, "%llx-%llx %7s %llx %*s %*s %399[^\n]", &a, &b, perms, &off, path) < 4) continue;
        const char *p = path;
        while (*p == ' ') ++p;
        e[n++] = (struct ps5wl_vm_entry){a, b, off, (perms[0] == 'r') | (perms[1] == 'w') << 1 | (perms[2] == 'x') << 2,
                                         (perms[0] == 'r') | (perms[1] == 'w') << 1 | (perms[2] == 'x') << 2, *p ? 2u : 0u,
                                         perms[3] == 's' ? 1u : 0u, 0, *p ? 1u : 0u};
    }
    fclose(f);
    return n;
}

static pthread_mutex_t report_lock = PTHREAD_MUTEX_INITIALIZER;

static void report(const char *why)
{
    const char *path = getenv("PMEM_CENSUS_OUT");
    FILE *f = path ? fopen(path, "a") : stderr;
    if (!f) return;
    pthread_mutex_lock(&report_lock);
    busy = 1;
    fprintf(f, "census: report begin why=%s\n", why);
    const char *t = getenv("PMEM_CENSUS_TOP");
    ps5wl_census_report(emit, f, resolve, t ? (unsigned)atoi(t) : 16u);
    static struct ps5wl_vm_entry entries[PS5WL_VMCENSUS_MAX_ENTRIES];
    const size_t n = read_maps(entries, PS5WL_VMCENSUS_MAX_ENTRIES);
    ps5wl_vmcensus_report(entries, n, 4096, 16, emit, f);
    struct mallinfo2 mi = mallinfo2();
    fprintf(f, "census: glibc mallinfo2 in_use=%zu (uordblks=%zu hblkhd=%zu) arena=%zu free=%zu mmapped_chunks=%zu\n",
            mi.uordblks + mi.hblkhd, mi.uordblks, mi.hblkhd, mi.arena, mi.fordblks, mi.hblks);
    {   /* the process's anonymous resident bytes, in the console log's own-vmmap line format so tools/census-readout.py reads both */
        FILE *st = fopen("/proc/self/status", "r");
        char l[256];
        unsigned long long kb = 0;
        while (st && fgets(l, sizeof(l), st)) if (sscanf(l, "RssAnon: %llu kB", &kb) == 1) break;
        if (st) fclose(st);
        fprintf(f, "host-memory: own-vmmap status=0 default_resident=%llu\n", kb * 1024);
    }
    fprintf(f, "census: report end\n");
    busy = 0;
    pthread_mutex_unlock(&report_lock);
    if (path) fclose(f);
}

static void on_usr1(int s) { (void)s; report("SIGUSR1"); }

static void *ticker(void *unused)
{
    (void)unused;
    const char *v = getenv("PMEM_CENSUS_INTERVAL_MS");
    const long ms = v ? atol(v) : 0;
    for (;;) {
        struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
        nanosleep(&ts, NULL);
        report("interval");
    }
    return NULL;
}

__attribute__((constructor)) static void ctor(void)
{
    init();
    signal(SIGUSR1, on_usr1);
    const char *v = getenv("PMEM_CENSUS_INTERVAL_MS");
    if (v && atol(v) > 0) {
        pthread_t t;
        busy = 1;
        pthread_create(&t, NULL, ticker, NULL);
        pthread_detach(t);
        busy = 0;
    }
}
__attribute__((destructor)) static void dtor(void) { report("exit"); }
