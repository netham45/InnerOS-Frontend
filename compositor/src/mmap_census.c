#define _GNU_SOURCE
#include "mmap_census.h"

#include "ps5log.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

struct entry {
    uintptr_t start;   /* 0 = empty, 1 = deleted */
    size_t len;
    uintptr_t pc;
};

#define EMPTY 0u
#define DELETED 1u

static struct entry table[PS5WL_MMAP_CENSUS_SLOTS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static size_t live, live_bytes;
static atomic_ullong dropped, dropped_bytes;
static struct entry snapshot[PS5WL_MMAP_CENSUS_SLOTS];
static size_t snapshot_count;

static size_t slot_of(uintptr_t start) { return (size_t)((start >> 12) * 0x9e3779b97f4a7c15ull >> 20) & (PS5WL_MMAP_CENSUS_SLOTS - 1); }

/* caller holds the lock */
static struct entry *find(uintptr_t start)
{
    for (size_t i = slot_of(start), n = 0; n < PS5WL_MMAP_CENSUS_SLOTS; i = (i + 1) & (PS5WL_MMAP_CENSUS_SLOTS - 1), n++) {
        if (table[i].start == EMPTY)
            return NULL;
        if (table[i].start == start)
            return &table[i];
    }
    return NULL;
}

static bool insert(uintptr_t start, size_t len, uintptr_t pc)
{
    for (size_t i = slot_of(start), n = 0; n < PS5WL_MMAP_CENSUS_SLOTS; i = (i + 1) & (PS5WL_MMAP_CENSUS_SLOTS - 1), n++)
        if (table[i].start == EMPTY || table[i].start == DELETED) {
            table[i] = (struct entry){ start, len, pc };
            live++;
            live_bytes += len;
            return true;
        }
    return false;
}

static void erase(struct entry *e)
{
    live--;
    live_bytes -= e->len;
    e->start = DELETED;
}

void ps5wl_mmap_census_add(void *addr, size_t len, void *pc)
{
    if (addr == MAP_FAILED || !len)
        return;
    pthread_mutex_lock(&lock);
    struct entry *old = find((uintptr_t)addr);   /* a fixed remap over an old mapping replaces it */
    if (old)
        erase(old);
    if (live >= PS5WL_MMAP_CENSUS_SLOTS * 3 / 4 || !insert((uintptr_t)addr, len, (uintptr_t)pc)) {
        atomic_fetch_add(&dropped, 1);
        atomic_fetch_add(&dropped_bytes, len);
    }
    pthread_mutex_unlock(&lock);
}

void ps5wl_mmap_census_remove(void *addr, size_t len)
{
    const uintptr_t lo = (uintptr_t)addr, hi = lo + len;
    pthread_mutex_lock(&lock);
    struct entry *e = find(lo);
    if (e && e->start + e->len <= hi) {         /* whole mapping, the usual case */
        erase(e);
    } else if (e) {                             /* head cut off: the rest keeps its caller at the new start */
        const uintptr_t pc = e->pc, end = e->start + e->len;
        erase(e);
        insert(hi, end - hi, pc);
    } else if (live) {                          /* a range inside or across recorded mappings */
        for (size_t i = 0; i < PS5WL_MMAP_CENSUS_SLOTS; i++) {
            struct entry *x = &table[i];
            if (x->start <= DELETED)
                continue;
            const uintptr_t xs = x->start, xe = xs + x->len;
            if (xe <= lo || xs >= hi)
                continue;
            const uintptr_t pc = x->pc;
            erase(x);
            if (xs < lo)
                insert(xs, lo - xs, pc);
            if (xe > hi)
                insert(hi, xe - hi, pc);
        }
    }
    pthread_mutex_unlock(&lock);
}

#if !PS5WL_ALLOC_CENSUS   /* with the allocation census backend/ps5/alloc_site.c owns the wrappers and feeds this table too */
extern void *__real_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off);
extern int __real_munmap(void *addr, size_t len);

void *__wrap_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
    void *p = __real_mmap(addr, len, prot, flags, fd, off);
    if (p != MAP_FAILED && (flags & MAP_ANON))
        ps5wl_mmap_census_add(p, len, __builtin_return_address(0));
    return p;
}

int __wrap_munmap(void *addr, size_t len)
{
    const int rc = __real_munmap(addr, len);
    if (rc == 0)
        ps5wl_mmap_census_remove(addr, len);
    return rc;
}
#endif

static int by_start(const void *a, const void *b)
{
    const struct entry *x = a, *y = b;
    return x->start < y->start ? -1 : x->start > y->start;
}

void ps5wl_mmap_census_begin(void)
{
    pthread_mutex_lock(&lock);
    snapshot_count = 0;
    for (size_t i = 0; i < PS5WL_MMAP_CENSUS_SLOTS; i++)
        if (table[i].start > DELETED)
            snapshot[snapshot_count++] = table[i];
    pthread_mutex_unlock(&lock);
    qsort(snapshot, snapshot_count, sizeof(snapshot[0]), by_start);
}

bool ps5wl_mmap_census_cover(uint64_t start, uint64_t end)
{
    size_t lo = 0, hi = snapshot_count;           /* first entry whose end is above start */
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (snapshot[mid].start + snapshot[mid].len <= start)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < snapshot_count && snapshot[lo].start < end;
}

static unsigned size_class(size_t len)
{
    return len <= (16u << 10) ? 0 : len <= (64u << 10) ? 1 : len <= (256u << 10) ? 2 : len <= (1u << 20) ? 3 :
           len < (2u << 20) ? 4 : len == (2u << 20) ? 5 : len <= (8u << 20) ? 6 : 7;
}

struct caller { uintptr_t pc; size_t count, bytes; };

void ps5wl_mmap_census_log(void)
{
    static const char *const names[PS5WL_MMAP_CENSUS_CLASSES] = { "<=16K", "<=64K", "<=256K", "<=1M", "<2M", "=2M", "<=8M", ">8M" };
    size_t count[PS5WL_MMAP_CENSUS_CLASSES] = { 0 }, bytes[PS5WL_MMAP_CENSUS_CLASSES] = { 0 };
    static struct caller callers[256];
    size_t ncallers = 0, overflow_count = 0, overflow_bytes = 0;
    for (size_t i = 0; i < snapshot_count; i++) {
        const unsigned c = size_class(snapshot[i].len);
        count[c]++;
        bytes[c] += snapshot[i].len;
        size_t k = 0;
        while (k < ncallers && callers[k].pc != snapshot[i].pc)
            k++;
        if (k == ncallers) {
            if (ncallers == sizeof(callers) / sizeof(callers[0])) {
                overflow_count++;
                overflow_bytes += snapshot[i].len;
                continue;
            }
            callers[ncallers++] = (struct caller){ snapshot[i].pc, 0, 0 };
        }
        callers[k].count++;
        callers[k].bytes += snapshot[i].len;
    }
    char line[640];
    size_t at;
    size_t total = 0;
    for (unsigned c = 0; c < PS5WL_MMAP_CENSUS_CLASSES; c++)
        total += bytes[c];
    at = (size_t)snprintf(line, sizeof(line), "host-memory: mmap-census live=%zu bytes=%zuMiB dropped=%llu/%lluMiB (anonymous mmaps made by the executable's own code) by size:",
                          snapshot_count, total >> 20, (unsigned long long)atomic_load(&dropped), (unsigned long long)(atomic_load(&dropped_bytes) >> 20));
    for (unsigned c = 0; c < PS5WL_MMAP_CENSUS_CLASSES && at < sizeof(line); c++)
        at += (size_t)snprintf(line + at, sizeof(line) - at, " %s:%zu/%zuMiB", names[c], count[c], bytes[c] >> 20);
    ps5log("%s", line);
    for (unsigned top = 0; top < 8; top++) {          /* top callers by bytes, selection */
        size_t best = ncallers;
        for (size_t k = 0; k < ncallers; k++)
            if (callers[k].count && (best == ncallers || callers[k].bytes > callers[best].bytes))
                best = k;
        if (best == ncallers)
            break;
        Dl_info info;
        const void *pc = (const void *)callers[best].pc;
        if (dladdr(pc, &info) && info.dli_fname)
            ps5log("host-memory: mmap-census caller #%u %s+0x%lx live=%zu bytes=%zuKiB", top + 1, info.dli_fname,
                   (unsigned long)((const char *)pc - (const char *)info.dli_fbase), callers[best].count, callers[best].bytes >> 10);
        else
            ps5log("host-memory: mmap-census caller #%u %p live=%zu bytes=%zuKiB", top + 1, pc, callers[best].count, callers[best].bytes >> 10);
        callers[best].count = 0;
    }
    if (overflow_count)
        ps5log("host-memory: mmap-census callers beyond 256 distinct: %zu mappings %zuKiB", overflow_count, overflow_bytes >> 10);
}
