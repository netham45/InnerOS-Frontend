/* SPDX-License-Identifier: MIT */
/* Guest pages for the GPU: run sets, mappings, the pool-chunk arena, limits and the Zink hand-over (gpud_guest.h, ps5wl_gpu_guest.h). */
#define _GNU_SOURCE 1
#include "gpud_guest.h"
#include "ps5wl_gpu_guest.h"
#include "ps5wl_gpud.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#ifdef PS5WL_PS5
#include <immintrin.h>
#endif

#define EXPORT __attribute__((visibility("default")))

static atomic_uint_fast64_t mapped_bytes;   /* every guest page gpud has mapped: maps and pool chunks */
static atomic_uint_fast64_t promised_room;  /* addresses kept for promises (gpud_guest_promise); changed under va_lock */

/* ---- the mapping backend ---- */
#ifdef PS5WL_PS5
static struct ps5wl_gpud_guest_ops backend;
static void *backend_opaque;
static atomic_bool backend_ready;

int ps5wl_gpud_guest_enable(const struct ps5wl_gpud_guest_ops *ops, void *opaque)
{
    if (!ops || !ops->reserve || !ops->map || !ops->unmap || !ops->room) return -EINVAL;
    if (atomic_load_explicit(&backend_ready, memory_order_acquire)) return -EALREADY;
    backend = *ops;
    backend_opaque = opaque;
    atomic_store_explicit(&backend_ready, true, memory_order_release);
    return 0;
}

bool gpud_guest_backend_ready(void)
{
    return atomic_load_explicit(&backend_ready, memory_order_acquire);
}

static int positive(int rc) { return rc < 0 ? -rc : rc; }

static int be_reserve(uint64_t bytes, uint64_t alignment, void **va)
{
    if (!gpud_guest_backend_ready()) return ENODEV;
    *va = NULL;
    const int rc = positive(backend.reserve(backend_opaque, bytes, alignment, va));
    return rc ? rc : !*va || ((uintptr_t)*va & (alignment - 1)) ? EPROTO : 0;
}

static int be_map(void *va, uint64_t addr, uint64_t bytes)
{
    return positive(backend.map(backend_opaque, va, addr, bytes));
}

static int be_unmap(void *va, uint64_t bytes, bool keep)
{
    return positive(backend.unmap(backend_opaque, va, bytes, keep));
}

static bool be_room(uint64_t bytes)
{
    return gpud_guest_backend_ready() && backend.room(backend_opaque, bytes) == 1;
}
#else
/* FreeBSD test bed: the core sends physical addresses; /dev/mem maps them. */
static int mem_fd = -1;
static pthread_once_t mem_once = PTHREAD_ONCE_INIT;

static void mem_open(void)
{
    const char *path = getenv(GPUD_GUEST_MEM_ENV);
    mem_fd = open(path && *path ? path : "/dev/mem", O_RDWR | O_CLOEXEC);
}

bool gpud_guest_backend_ready(void)
{
    pthread_once(&mem_once, mem_open);
    return mem_fd >= 0;
}

static int be_reserve(uint64_t bytes, uint64_t alignment, void **va)
{
    if (!gpud_guest_backend_ready()) return ENODEV;
    const size_t span = (size_t)(bytes + alignment);
    char *raw = mmap(NULL, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) return errno;
    char *base = (char *)(((uintptr_t)raw + alignment - 1) & ~(uintptr_t)(alignment - 1));
    if (base > raw) munmap(raw, (size_t)(base - raw));
    munmap(base + bytes, (size_t)(raw + span - (base + bytes)));
    *va = base;
    return 0;
}

static int be_map(void *va, uint64_t addr, uint64_t bytes)
{
    void *at = mmap(va, (size_t)bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, mem_fd, (off_t)addr);
    return at == va ? 0 : errno ? errno : EPROTO;
}

#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0     /* FreeBSD: no page is reserved before it is touched anyway */
#endif
static int be_unmap(void *va, uint64_t bytes, bool keep)
{
    if (!keep) return munmap(va, (size_t)bytes) ? errno : 0;
    /* zero pages stand for the PS5's spare block */
    void *at = mmap(va, (size_t)bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    return at == va ? 0 : errno;
}

uint64_t gpud_guest_test_room = UINT64_MAX;
static bool be_room(uint64_t bytes) { return bytes <= gpud_guest_test_room; }
#endif

/* Room for `bytes` more addresses beside what is promised to others (`own`: the asker's part of the promises). */
static bool room_beside(uint64_t bytes, uint64_t own)
{
    return be_room(bytes + atomic_load_explicit(&promised_room, memory_order_relaxed) - own);
}

EXPORT int ps5wl_gpu_map_room(uint64_t bytes) { return room_beside(bytes, 0); }

#include "gpud_guest_va.h"

/* The most addresses maps of `bytes` in all can take: one of 2 MiB or more loses less than 2 MiB before it, to its first run's offset, and less than
 * 2 MiB to alignment; smaller ones lie side by side.  And the spare block at each end. */
static uint64_t promise_room(uint64_t bytes) { return bytes ? 3 * bytes + 2 * VA_BLOCK : 0; }

uint64_t gpud_guest_promise(uint64_t held, uint64_t want)
{
    pthread_mutex_lock(&va_lock);
    const uint64_t others = atomic_load_explicit(&promised_room, memory_order_relaxed) - promise_room(held);
    if (want <= held || (gpud_guest_backend_ready() && va_left() >= others + promise_room(want) && be_room(others + promise_room(want)))) {
        atomic_store_explicit(&promised_room, others + promise_room(want), memory_order_relaxed);
        held = want;
    }
    pthread_mutex_unlock(&va_lock);
    return held;
}

/* Runs back to back from va.  On failure everything placed is unmapped again, the failing run included (the backend may have placed part
 * of it: a run can cross donated extents), and the range stays the caller's; EIO = that failed too. */
static int place_runs(uint8_t *va, const struct gpud_guest_run *runs, uint32_t nruns)
{
    uint64_t at = 0;
    for (uint32_t i = 0; i < nruns; i++) {
        const int rc = be_map(va + at, runs[i].addr, runs[i].length);
        if (rc) {
            if (be_unmap(va, at + runs[i].length, true)) return EIO;
            return rc == ENOMEM || rc == EINVAL || rc == EFAULT ? ENOMEM : rc;
        }
        at += runs[i].length;
    }
    return 0;
}

/* ---- the guest pages handed over: no page twice ----
 * Every page of a storage, a Venus blob or a pool chunk is the GPU's until its proof; a second hand-over of one of them while it is mapped
 * is refused (the guest would otherwise free it while the first mapping lives).  Sorted, disjoint [addr, end). */
struct claim { uint64_t addr, end; };
static pthread_mutex_t claims_lock = PTHREAD_MUTEX_INITIALIZER;
static struct claim *claims;
static size_t claims_n, claims_cap;
static _Atomic(pthread_t) claims_grower;     /* allocates with claims_lock held, which the next chunk needs (ps5wl_gpud_heap_feeds) */

/* The first claim whose end lies above addr. Called with claims_lock held. */
static size_t claim_find(uint64_t addr)
{
    size_t lo = 0, hi = claims_n;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (claims[mid].end <= addr) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static int run_order(const void *a, const void *b)
{
    const uint64_t x = ((const struct gpud_guest_run *)a)->addr, y = ((const struct gpud_guest_run *)b)->addr;
    return x < y ? -1 : x > y;
}

/* `runs` sorted by address (run_order): one pass over the table from the first of them, O(claims + runs).  A blob of scattered 4 KiB frames is
 * thousands of runs; removing them one memmove each was quadratic, seconds per blob on the test bed. */
static void claims_remove_locked(const struct gpud_guest_run *runs, uint32_t nruns)
{
    if (!nruns) return;
    size_t w = claim_find(runs[0].addr), j = 0;
    for (size_t i = w; i < claims_n; i++) {
        while (j < nruns && runs[j].addr < claims[i].addr) j++;
        if (j == nruns) {
            memmove(claims + w, claims + i, (claims_n - i) * sizeof(*claims));
            w += claims_n - i;
            break;
        }
        if (runs[j].addr == claims[i].addr) j++;
        else claims[w++] = claims[i];
    }
    claims_n = w;
}

static void claims_remove(const struct gpud_guest_run *runs, uint32_t nruns)
{
    pthread_mutex_lock(&claims_lock);
    claims_remove_locked(runs, nruns);
    pthread_mutex_unlock(&claims_lock);
}

/* `runs` sorted by address (run_order).  0, EINVAL (a page is already handed over, or named twice in this set: nothing claimed) or ENOMEM.
 * The set is checked against the table by binary search and merged into it in one pass from the end, O(claims + runs log claims). */
static int claims_add_locked(const struct gpud_guest_run *runs, uint32_t nruns)
{
    for (uint32_t i = 1; i < nruns; i++)
        if (runs[i].addr < runs[i - 1].addr + runs[i - 1].length) return EINVAL;
    int rc = 0;
    for (uint32_t i = 0; i < nruns && !rc; i++) {
        const size_t at = claim_find(runs[i].addr);
        if (at < claims_n && claims[at].addr < runs[i].addr + runs[i].length) rc = EINVAL;
    }
    if (!rc && claims_n + nruns > claims_cap) {
        const size_t cap = (claims_n + nruns) * 2;
        atomic_store(&claims_grower, pthread_self());
        struct claim *grown = realloc(claims, cap * sizeof(*claims));
        atomic_store(&claims_grower, (pthread_t)0);
        if (!grown) rc = ENOMEM;
        else { claims = grown; claims_cap = cap; }
    }
    if (!rc) {
        size_t i = claims_n, j = nruns, k = claims_n + nruns;
        while (j) {
            if (i && claims[i - 1].addr > runs[j - 1].addr) claims[--k] = claims[--i];
            else { --j; claims[--k] = (struct claim){runs[j].addr, runs[j].addr + runs[j].length}; }
        }
        claims_n += nruns;
    }
    return rc;
}

static int claims_add(const struct gpud_guest_run *runs, uint32_t nruns)
{
    pthread_mutex_lock(&claims_lock);
    const int rc = claims_add_locked(runs, nruns);
    pthread_mutex_unlock(&claims_lock);
    return rc;
}

/* ---- run sets on the wire ---- */
void gpud_guest_runs_reset(struct gpud_guest_runs *rx)
{
    free(rx->runs);
    *rx = (struct gpud_guest_runs){0};
}

int gpud_guest_runs_add(struct gpud_guest_runs *rx, const uint32_t *w, uint32_t n)
{
    if (n < 3) goto invalid;
    const uint32_t total = w[0], start = w[1], count = w[2];
    if (!count || count > GPUD_GUEST_RUNS_CHUNK || n != 3 + 3 * count || !total || total > GPUD_GUEST_MAX_RUNS)
        goto invalid;
    if (!start) {
        gpud_guest_runs_reset(rx);
        rx->runs = malloc(sizeof(*rx->runs) * total);
        if (!rx->runs) return ENOMEM;
        rx->total = total;
    } else if (!rx->runs || total != rx->total || start != rx->have) {
        goto invalid;
    }
    if (count > rx->total - rx->have) goto invalid;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t *r = w + 3 + 3 * i;
        const uint64_t addr = r[0] | (uint64_t)r[1] << 32, length = r[2];
        if (!length || (addr | length) & (GPUD_GUEST_RUN_UNIT - 1) || addr > UINT64_MAX - length) goto invalid;
        rx->runs[rx->have + i] = (struct gpud_guest_run){addr, length};
    }
    rx->have += count;
    return rx->have == rx->total ? 0 : EINPROGRESS;
invalid:
    gpud_guest_runs_reset(rx);
    return EINVAL;
}

static int runs_bytes(const struct gpud_guest_run *runs, uint32_t nruns, uint64_t *bytes)
{
    uint64_t total = 0;
    for (uint32_t i = 0; i < nruns; i++) {
        if (runs[i].length > (UINT64_C(1) << 40) - total) return EINVAL;
        total += runs[i].length;
    }
    *bytes = total;
    return nruns && total ? 0 : EINVAL;
}

/* ---- mappings ---- */
struct gpud_guest_map {
    struct gpud_guest_map *parent;   /* a child view (gpud_guest_map_child): no mapping of its own */
    void *va;
    uint64_t bytes;
    void *base;           /* the range va lies in (va_take), and its size (va - base: the first run's offset into its 2 MiB block) */
    uint64_t reserved;
    struct gpud_guest_run *claimed;  /* the runs handed over (claims_add), in address order, released when the pages are unmapped; NULL: a window */
    struct gpud_guest_run *placed;   /* the same as they lie from va on (imports_lock); as many, a move may cut some of both */
    uint32_t nclaimed;
    bool gl;              /* counted in gl_bytes */
    struct gpud_guest_image image;
    atomic_bool has_image;           /* image is set and does not change any more */
    atomic_uint holds;
    atomic_uint refs;     /* the holds together count once, plus one per observer */
    atomic_int state;
};

static atomic_uint_fast64_t gl_bytes;
static atomic_uint creating;   /* maps and chunks being placed: GUEST_PAGES_RELEASE must not report their bytes as settled */

/* ---- the GPU's imports of mapped pages ----
 * munmap clears the GPU's translations but does not wait for the GPU's accesses in flight, so a mapping may go only once every GPU queue
 * that could reach it has passed the work submitted before its memory was freed.  RADV reports each host-pointer BO it creates over a
 * mapping (ps5wl_host_pointer_imported, inside vkAllocateMemory) and its retirement once the queue's marker passed the free
 * (ps5wl_host_pointer_retired); each such BO holds the mapping in between.  A lost queue never retires, so its pages are never proved free.
 * Venus memory and Zink's guest storage both go this way. */
static pthread_mutex_t imports_lock = PTHREAD_MUTEX_INITIALIZER;
static struct gpud_guest_map **live;          /* mappings by va (sorted) */
static size_t live_n, live_cap;
struct gpu_import { const void *va; uint64_t bytes; struct gpud_guest_map *map; unsigned count; };
static struct gpu_import *imports;            /* by va, bytes (sorted) */
static size_t imports_n, imports_cap;

static bool grow(void **array, size_t *cap, size_t need, size_t size)
{
    if (need <= *cap) return true;
    const size_t next = need * 2;
    void *grown = realloc(*array, next * size);
    if (!grown) return false;
    *array = grown;
    *cap = next;
    return true;
}

/* The first live mapping whose va is above `va`.  Called with imports_lock held. */
static size_t live_after(const void *va)
{
    size_t lo = 0, hi = live_n;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if ((uintptr_t)live[mid]->va <= (uintptr_t)va) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static bool live_add(struct gpud_guest_map *map)
{
    pthread_mutex_lock(&imports_lock);
    const bool ok = grow((void **)&live, &live_cap, live_n + 1, sizeof(*live));
    if (ok) {
        const size_t at = live_after(map->va);
        memmove(live + at + 1, live + at, (live_n - at) * sizeof(*live));
        live[at] = map;
        live_n++;
    }
    pthread_mutex_unlock(&imports_lock);
    return ok;
}

static void live_remove(struct gpud_guest_map *map)
{
    pthread_mutex_lock(&imports_lock);
    const size_t at = live_after(map->va);
    if (at && live[at - 1] == map) {
        memmove(live + at - 1, live + at, (live_n - at) * sizeof(*live));
        live_n--;
    }
    pthread_mutex_unlock(&imports_lock);
}

/* The import record of (va, bytes), or where it goes.  Called with imports_lock held. */
static size_t import_find(const void *va, uint64_t bytes)
{
    size_t lo = 0, hi = imports_n;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        const struct gpu_import *it = &imports[mid];
        if ((uintptr_t)it->va < (uintptr_t)va || (it->va == va && it->bytes < bytes)) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

EXPORT void ps5wl_host_pointer_imported(const void *pointer, uint64_t bytes)
{
    pthread_mutex_lock(&imports_lock);
    const size_t at = live_after(pointer);
    struct gpud_guest_map *map = at ? live[at - 1] : NULL;
    if (map && (uintptr_t)pointer - (uintptr_t)map->va + bytes <= map->bytes && gpud_guest_map_try_hold(map)) {
        const size_t i = import_find(pointer, bytes);
        if (i < imports_n && imports[i].va == pointer && imports[i].bytes == bytes) {
            imports[i].count++;          /* one hold per BO: the same range imported again */
        } else if (grow((void **)&imports, &imports_cap, imports_n + 1, sizeof(*imports))) {
            memmove(imports + i + 1, imports + i, (imports_n - i) * sizeof(*imports));
            imports[i] = (struct gpu_import){pointer, bytes, map, 1};
            imports_n++;
        } else {
            /* no record: the pages could never be proved free, so they never are (the hold stays, the mapping is never unmapped) */
        }
    }
    pthread_mutex_unlock(&imports_lock);
}

EXPORT void ps5wl_host_pointer_retired(const void *pointer, uint64_t bytes)
{
    struct gpud_guest_map *map = NULL;
    pthread_mutex_lock(&imports_lock);
    const size_t i = import_find(pointer, bytes);
    if (i < imports_n && imports[i].va == pointer && imports[i].bytes == bytes) {
        map = imports[i].map;
        if (!--imports[i].count) {
            memmove(imports + i, imports + i + 1, (imports_n - i - 1) * sizeof(*imports));
            imports_n--;
        }
    }
    pthread_mutex_unlock(&imports_lock);
    if (map) gpud_guest_map_drop(map);
}

/* Maps of 2 MiB or more lie at a VA congruent to their first run's guest offset modulo 2 MiB: the guest's large blocks are 2 MiB aligned, so
 * VA and memory line up and the GPU and the console's page tables use 2 MiB leaves (one table page per 2 MiB otherwise, from the system's
 * fixed pool).  All lie at 64 KiB, the alignment of every tiled image layout of this GPU, wherever in 64 KiB the first run starts: the driver
 * refuses storage that does not. */
static int map_create(const struct gpud_guest_run *runs, uint32_t nruns, bool claim, uint64_t own_room, struct gpud_guest_map **out)
{
    *out = NULL;
    uint64_t bytes;
    int rc = runs_bytes(runs, nruns, &bytes);
    if (rc) return rc;
    struct gpud_guest_map *map = calloc(1, sizeof(*map));
    struct gpud_guest_run *claimed = claim ? malloc(2 * nruns * sizeof(*claimed)) : NULL;
    if (!map || (claim && !claimed)) {
        free(map);
        free(claimed);
        return ENOMEM;
    }
    if (claim) {   /* the claims and their release take the runs in address order */
        memcpy(claimed, runs, nruns * sizeof(*claimed));
        qsort(claimed, nruns, sizeof(*claimed), run_order);
        memcpy(claimed + nruns, runs, nruns * sizeof(*claimed));
    }
    rc = claim ? claims_add(claimed, nruns) : 0;
    if (rc) {
        free(map);
        free(claimed);
        return rc;
    }
    map->claimed = claimed;
    map->placed = claimed ? claimed + nruns : NULL;
    map->nclaimed = claimed ? nruns : 0;
    atomic_init(&map->holds, 1);
    atomic_init(&map->refs, 1);
    atomic_init(&map->state, GPUD_GUEST_MAPPED);
    atomic_fetch_add_explicit(&creating, 1, memory_order_acq_rel);
    const bool large = bytes >= VA_BLOCK;
    const uint64_t lead = large ? runs[0].addr & (VA_BLOCK - VA_UNIT) : 0;
    map->reserved = bytes + lead;
    rc = va_take(map->reserved, large ? VA_BLOCK : VA_UNIT, own_room, &map->base);
    if (rc) {
        rc = rc == ENODEV ? ENODEV : ENOMEM;
    } else {
        map->va = (uint8_t *)map->base + lead;
        /* counted before the first page is placed: a release that reads 0 bytes can never race a mapping in progress */
        atomic_fetch_add_explicit(&mapped_bytes, bytes, memory_order_relaxed);
        rc = place_runs(map->va, runs, nruns);
        if (rc && rc != EIO) {
            if (va_give(map->base, map->reserved)) rc = EIO;
            else atomic_fetch_sub_explicit(&mapped_bytes, bytes, memory_order_relaxed);
        }
        map->bytes = bytes;
        if (!rc && !live_add(map)) {
            rc = va_give(map->base, map->reserved) ? EIO : ENOMEM;
            if (rc == ENOMEM) atomic_fetch_sub_explicit(&mapped_bytes, bytes, memory_order_relaxed);
        }
    }
    atomic_fetch_sub_explicit(&creating, 1, memory_order_acq_rel);
    if (rc) {
        /* EIO: stuck, the pages stay counted as mapped and stay claimed (never reused) */
        if (claim && rc != EIO) claims_remove(claimed, nruns);
        free(map);
        free(claimed);
        return rc;
    }
    *out = map;
    return 0;
}

int gpud_guest_map_create(const struct gpud_guest_run *runs, uint32_t nruns, bool claim, struct gpud_guest_map **out)
{
    return map_create(runs, nruns, claim, 0, out);
}

int gpud_guest_map_create_promised(const struct gpud_guest_run *runs, uint32_t nruns, uint64_t held, struct gpud_guest_map **out)
{
    return map_create(runs, nruns, true, promise_room(held), out);
}

int gpud_guest_map_child(struct gpud_guest_map *parent, struct gpud_guest_map **out)
{
    *out = NULL;
    if (!gpud_guest_map_try_hold(parent)) return ENOENT;
    struct gpud_guest_map *map = calloc(1, sizeof(*map));
    if (!map) {
        gpud_guest_map_drop(parent);
        return ENOMEM;
    }
    map->parent = parent;
    map->va = parent->va;
    map->bytes = parent->bytes;
    atomic_init(&map->holds, 1);
    atomic_init(&map->refs, 1);
    atomic_init(&map->state, GPUD_GUEST_MAPPED);
    *out = map;
    return 0;
}

void *gpud_guest_map_va(const struct gpud_guest_map *map) { return map->va; }
uint64_t gpud_guest_map_bytes(const struct gpud_guest_map *map) { return map->bytes; }

void gpud_guest_map_hold(struct gpud_guest_map *map)
{
    atomic_fetch_add_explicit(&map->holds, 1, memory_order_relaxed);
}

bool gpud_guest_map_try_hold(struct gpud_guest_map *map)
{
    unsigned holds = atomic_load_explicit(&map->holds, memory_order_relaxed);
    while (holds && !atomic_compare_exchange_weak_explicit(&map->holds, &holds, holds + 1,
                                                           memory_order_acquire, memory_order_relaxed)) {}
    return holds != 0;
}

static void map_put(struct gpud_guest_map *map)
{
    if (atomic_fetch_sub_explicit(&map->refs, 1, memory_order_acq_rel) == 1) {
        free(map->claimed);
        free(map);
    }
}

int gpud_guest_map_drop(struct gpud_guest_map *map)
{
    if (atomic_fetch_sub_explicit(&map->holds, 1, memory_order_acq_rel) != 1)
        return 0;
    bool unmapped;
    if (map->parent) {
        unmapped = !gpud_guest_map_drop(map->parent);
    } else {
        live_remove(map);
        unmapped = !va_give(map->base, map->reserved);
        if (unmapped) {
            atomic_fetch_sub_explicit(&mapped_bytes, map->bytes, memory_order_relaxed);
            if (map->gl) atomic_fetch_sub_explicit(&gl_bytes, map->bytes, memory_order_relaxed);
            if (map->claimed) claims_remove(map->claimed, map->nclaimed);
        }
    }
    atomic_store_explicit(&map->state, unmapped ? GPUD_GUEST_UNMAPPED : GPUD_GUEST_UNMAP_FAILED, memory_order_release);
    map_put(map);
    return unmapped ? 0 : EIO;
}

void gpud_guest_map_observe(struct gpud_guest_map *map)
{
    atomic_fetch_add_explicit(&map->refs, 1, memory_order_relaxed);
}

enum gpud_guest_map_state gpud_guest_map_state(const struct gpud_guest_map *map)
{
    return atomic_load_explicit(&map->state, memory_order_acquire);
}

void gpud_guest_map_unobserve(struct gpud_guest_map *map)
{
    map_put(map);
}

/* ---- other pages behind a map ----
 * A copy and new mappings at the same addresses.  Nobody may use the old pages between the two: the guest's programs do not (their kernel took the pages away from them before
 * it asked), the GPU stands still (ps5wl_radv_memory_move), and gpud's own writes keep out (ps5wl_guest_write_begin). */
#define MOVE_WAIT_NS (UINT64_C(500) * 1000000)      /* for the GPU to come to rest: nothing more is drawn meanwhile */

struct move_piece {
    struct gpud_guest_map *map;
    uint8_t *va;
    uint64_t from, to, bytes;
    uint8_t *copy;          /* where `to` is mapped meanwhile */
};
struct move {
    struct move_piece *piece;
    uint32_t n;
    bool writes_out;        /* write_lock is held */
};
static pthread_mutex_t move_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_rwlock_t write_lock = PTHREAD_RWLOCK_INITIALIZER;
static ps5wl_memory_move_fn *memory_move;

EXPORT void ps5wl_guest_write_begin(void) { pthread_rwlock_rdlock(&write_lock); }
EXPORT void ps5wl_guest_write_end(void) { pthread_rwlock_unlock(&write_lock); }

void gpud_guest_set_memory_move(ps5wl_memory_move_fn *fn) { memory_move = fn; }

#ifdef PS5WL_PS5
/* The CPU's caches may hold older bytes than the GPU wrote, and the GPU does not look into them: read past them, write past them. */
__attribute__((target("clflushopt,avx"))) static void copy_pages(uint8_t *to, const uint8_t *from, uint64_t bytes)
{
    for (uint64_t at = 0; at < bytes; at += 4096) {
        for (unsigned line = 0; line < 4096; line += 64) _mm_clflushopt((void *)(from + at + line));
        _mm_mfence();
        for (unsigned i = 0; i < 4096; i += 32)
            _mm256_stream_si256((__m256i *)(to + at + i), _mm256_load_si256((const __m256i *)(from + at + i)));
    }
    _mm_sfence();
}
#else
static void copy_pages(uint8_t *to, const uint8_t *from, uint64_t bytes) { memcpy(to, from, (size_t)bytes); }
#endif

/* ps5wl_memory_move_fn's `move` */
static int move_run(void *data, int back)
{
    struct move *m = data;
    if (!m->writes_out) {
        pthread_rwlock_wrlock(&write_lock);
        m->writes_out = true;
    }
    for (uint32_t i = 0; !back && i < m->n; i++) copy_pages(m->piece[i].copy, m->piece[i].va, m->piece[i].bytes);
    uint32_t placed = 0;
    int rc = 0;
    while (!back && placed < m->n && !rc) {
        const struct move_piece *p = &m->piece[placed++];
        rc = be_map(p->va, p->to, p->bytes);
    }
    if (!back && !rc) return 0;
    if (back) placed = m->n;
    while (placed--)        /* the old pages still have everything */
        if (be_map(m->piece[placed].va, m->piece[placed].from, m->piece[placed].bytes)) return EIO;
    return back ? 0 : ENOMEM;
}

struct move_pair { uint64_t from, to, bytes, at; };   /* at: where `to` lies in the copy's range */

static int pair_order(const void *a, const void *b)
{
    const uint64_t x = ((const struct move_pair *)a)->from, y = ((const struct move_pair *)b)->from;
    return x < y ? -1 : x > y;
}

/* The parts of the live maps that lie in `pairs` (by address), a map's in the order of its addresses, each map held once for all of its own.  How many bytes; the caller drops the holds. */
static uint64_t move_find(const struct move_pair *pairs, uint32_t npairs, uint8_t *copy, struct move *m)
{
    uint64_t found = 0;
    size_t cap = 0;
    pthread_mutex_lock(&imports_lock);
    for (size_t l = 0; l < live_n; l++) {
        struct gpud_guest_map *map = live[l];
        uint8_t *va = map->va;
        bool held = false;
        for (uint32_t r = 0; r < map->nclaimed; va += map->placed[r++].length) {
            const uint64_t start = map->placed[r].addr, end = start + map->placed[r].length;
            uint32_t lo = 0, hi = npairs;
            while (lo < hi) {
                const uint32_t mid = lo + (hi - lo) / 2;
                if (pairs[mid].from + pairs[mid].bytes <= start) lo = mid + 1;
                else hi = mid;
            }
            for (; lo < npairs && pairs[lo].from < end; lo++) {
                const struct move_pair *p = &pairs[lo];
                const uint64_t a = p->from > start ? p->from : start, b = p->from + p->bytes < end ? p->from + p->bytes : end;
                if (!grow((void **)&m->piece, &cap, m->n + 1, sizeof(*m->piece)) || (!held && !gpud_guest_map_try_hold(map))) goto out;
                held = true;
                m->piece[m->n++] = (struct move_piece){map, va + (a - start), a, p->to + (a - p->from), b - a, copy + p->at + (a - p->from)};
                found += b - a;
            }
        }
    }
out:
    pthread_mutex_unlock(&imports_lock);
    return found;
}

/* The runs of a map with its n pieces moved, as they lie, then once more by address; *count of them.  NULL: no memory. */
static struct gpud_guest_run *move_runs(const struct gpud_guest_map *map, const struct move_piece *piece, uint32_t n, uint32_t *count)
{
    const uint32_t most = map->nclaimed + 2 * n;
    struct gpud_guest_run *runs = malloc(2 * (size_t)most * sizeof(*runs));
    uint32_t k = 0;
    if (!runs) return NULL;
    for (uint32_t r = 0; r < map->nclaimed; r++) {
        uint64_t at = map->placed[r].addr;
        const uint64_t end = at + map->placed[r].length;
        for (; n && piece->from >= at && piece->from < end; piece++, n--) {
            if (piece->from > at) runs[k++] = (struct gpud_guest_run){at, piece->from - at};
            runs[k++] = (struct gpud_guest_run){piece->to, piece->bytes};
            at = piece->from + piece->bytes;
        }
        if (at < end) runs[k++] = (struct gpud_guest_run){at, end - at};
    }
    memcpy(runs + k, runs, k * sizeof(*runs));
    qsort(runs, k, sizeof(*runs), run_order);
    *count = k;
    return runs;
}

int gpud_guest_move(const struct gpud_guest_run *runs, uint32_t nruns)
{
    uint64_t bytes, at = 0;
    if (runs_bytes(runs, nruns, &bytes) || bytes % 2) return EINVAL;
    bytes /= 2;
    uint32_t half = 0;
    while (at < bytes) at += runs[half++].length;
    if (at != bytes) return EINVAL;
    const struct gpud_guest_run *to = runs + half;
    const uint32_t nto = nruns - half;

    struct gpud_guest_run *claimed = malloc(nto * sizeof(*claimed));
    struct move_pair *pairs = malloc(nruns * sizeof(*pairs));
    struct ps5wl_moved *moved = NULL;
    struct { struct gpud_guest_map *map; struct gpud_guest_run *runs; uint32_t n; } *maps = NULL;
    struct move m = {0};
    uint32_t npairs = 0, nmaps = 0;
    void *copy = NULL;
    int rc = claimed && pairs ? 0 : ENOMEM;
    if (!rc) {
        memcpy(claimed, to, nto * sizeof(*claimed));
        qsort(claimed, nto, sizeof(*claimed), run_order);
        rc = claims_add(claimed, nto);
    }
    if (rc) {
        free(claimed);
        free(pairs);
        return rc;
    }
    uint64_t f_done = 0, t_done = 0;
    at = 0;
    for (uint32_t f = 0, t = 0; at < bytes; ) {
        const uint64_t f_left = runs[f].length - f_done, t_left = to[t].length - t_done, step = f_left < t_left ? f_left : t_left;
        pairs[npairs++] = (struct move_pair){runs[f].addr + f_done, to[t].addr + t_done, step, at};
        at += step;
        if ((f_done += step) == runs[f].length) f++, f_done = 0;
        if ((t_done += step) == to[t].length) t++, t_done = 0;
    }
    qsort(pairs, npairs, sizeof(*pairs), pair_order);

    pthread_mutex_lock(&move_lock);
    atomic_fetch_add_explicit(&creating, 1, memory_order_acq_rel);
    /* the new pages are mapped before the GPU has to stand still */
    rc = va_take(bytes, VA_BLOCK, 0, &copy);
    if (!rc) rc = place_runs(copy, to, nto);
    if (!rc && move_find(pairs, npairs, copy, &m) != bytes) rc = EAGAIN;
    if (!rc && (!(moved = malloc(m.n * sizeof(*moved))) || !(maps = malloc(m.n * sizeof(*maps))))) rc = ENOMEM;
    for (uint32_t i = 0, end; !rc && i < m.n; i = end) {
        for (end = i; end < m.n && m.piece[end].map == m.piece[i].map; end++)
            moved[end] = (struct ps5wl_moved){m.piece[end].va, m.piece[end].bytes};
        maps[nmaps].map = m.piece[i].map;
        maps[nmaps].runs = move_runs(m.piece[i].map, m.piece + i, end - i, &maps[nmaps].n);
        if (!maps[nmaps].runs) rc = ENOMEM;
        else nmaps++;
    }
    if (!rc) rc = memory_move ? memory_move(moved, m.n, MOVE_WAIT_NS, move_run, &m) : move_run(&m, 0);
    if (m.writes_out) pthread_rwlock_unlock(&write_lock);
    if (!rc) {
        pthread_mutex_lock(&imports_lock);
        pthread_mutex_lock(&claims_lock);
        claims_remove_locked(claimed, nto);
        for (uint32_t i = 0; i < nmaps; i++) claims_remove_locked(maps[i].map->claimed, maps[i].map->nclaimed);
        for (uint32_t i = 0; i < nmaps; i++) {
            struct gpud_guest_map *map = maps[i].map;
            free(map->claimed);
            map->claimed = maps[i].runs;
            map->placed = maps[i].runs + maps[i].n;
            map->nclaimed = maps[i].n;
            maps[i].runs = NULL;
            /* no memory: these pages are then not known as handed over, which only a second hand-over would show */
            (void)claims_add_locked(map->claimed, map->nclaimed);
        }
        pthread_mutex_unlock(&claims_lock);
        pthread_mutex_unlock(&imports_lock);
    } else if (rc != EIO) {
        claims_remove(claimed, nto);
    }
    /* the spare block goes back behind the copy's range; when that fails the new pages stay mapped there too, beside the maps they are part of now */
    if (copy) (void)va_give(copy, bytes);
    for (uint32_t i = 0; i < m.n; i++)
        if (!i || m.piece[i].map != m.piece[i - 1].map) (void)gpud_guest_map_drop(m.piece[i].map);
    atomic_fetch_sub_explicit(&creating, 1, memory_order_acq_rel);
    pthread_mutex_unlock(&move_lock);
    for (uint32_t i = 0; i < nmaps; i++) free(maps[i].runs);
    free(maps);
    free(moved);
    free(m.piece);
    free(pairs);
    free(claimed);
    return rc;
}

void gpud_guest_map_set_image(struct gpud_guest_map *map, const struct gpud_guest_image *image)
{
    if (map->parent) map = map->parent;
    if (atomic_load_explicit(&map->has_image, memory_order_relaxed)) return;
    map->image = *image;
    atomic_store_explicit(&map->has_image, true, memory_order_release);
}

bool gpud_guest_map_image(const struct gpud_guest_map *map, struct gpud_guest_image *image)
{
    if (map->parent) map = map->parent;
    if (!atomic_load_explicit(&map->has_image, memory_order_acquire)) return false;
    *image = map->image;
    return true;
}

uint64_t gpud_guest_mapped_bytes(void)
{
    return atomic_load_explicit(&mapped_bytes, memory_order_relaxed);
}

void gpud_guest_map_set_gl(struct gpud_guest_map *map)
{
    if (map->gl || map->parent) return;
    map->gl = true;
    atomic_fetch_add_explicit(&gl_bytes, map->bytes, memory_order_relaxed);
}

uint64_t gpud_guest_gl_bytes(void)
{
    return atomic_load_explicit(&gl_bytes, memory_order_relaxed);
}

bool gpud_guest_changing(void)
{
    return atomic_load_explicit(&creating, memory_order_acquire) != 0;
}

/* ---- the arena over the pool chunks ----
 * A chunk is one of the guest's 2 MiB blocks, so that what no allocation uses goes back whatever lies around it.  The guest names a chunk by an id of
 * its own; where it lies in the arena is decided here, so that chunks come together where a large request needs them.  Allocations never span a missing
 * chunk.  The arena wants the chunks that hold allocations plus some empty ones, ARENA_SLACK or fewer when the guest is short of memory, and,
 * after an allocation failed for want of a free run, enough more for that request until one succeeds. */
#define ARENA_CHUNKS 4096u                                       /* 8 GiB of VA: all the GPU memory a guest on the console can have */
#define ARENA_GRANULE (UINT64_C(64) << 10)
#define CHUNK_GRANULES (unsigned)(GPUD_GUEST_CHUNK / ARENA_GRANULE)
#define ARENA_WORDS (ARENA_CHUNKS * CHUNK_GRANULES / 64u)
#define ARENA_ALIGN (UINT64_C(64) << 20)
#define ARENA_INITIAL 128u                                       /* 256 MiB, unless the guest is short */
#define ARENA_SLACK 96u                                          /* 192 MiB of empty chunks */
#define ARENA_RAISE 8u                                           /* the wanted number rises by so many at least while there are empty chunks, */
#define ARENA_LOWER 16u                                          /* and falls by so many: a block at a chunk's edge asks for nothing */
#define ARENA_WAIT_MS 2000u                                      /* a growth wait on the asking client's own thread */
#define HEAP_WAIT_MS 10000u                                      /* malloc's: the guest tries a refused chunk again within 2 s */
#define HEAP_FEEDER_MS 10u

static pthread_mutex_t arena_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t arena_wanted_cond = PTHREAD_COND_INITIALIZER;
static pthread_cond_t arena_grown_cond = PTHREAD_COND_INITIALIZER;
static uint8_t *arena_base;
/* All by the chunk's place in the arena, but place_of. */
static bool chunk_present[ARENA_CHUNKS];    /* mapped and allocatable */
static uint32_t chunk_id[ARENA_CHUNKS];     /* the guest's id of a present chunk */
static uint32_t place_of[ARENA_CHUNKS];     /* by id: its place + 1, 0 when the guest has not given it */
static struct gpud_guest_run *chunk_runs[ARENA_CHUNKS];
static uint32_t chunk_nruns[ARENA_CHUNKS];
static uint32_t arena_present, arena_busy;   /* present chunks, and those of them with allocations */
static uint32_t arena_top;                   /* no chunk is present from here on */
static bool arena_changing;          /* a GIVE or TAKE is mapping outside the lock */
static bool arena_stuck;             /* a chunk's pages could not be unmapped: no chunk is given or taken again */
static uint32_t arena_wanted = ARENA_INITIAL;
static uint32_t arena_slack = ARENA_SLACK;
static uint32_t arena_demand;                /* chunks a failed request needs in a row, until an allocation succeeds */
static uint64_t arena_bits[ARENA_WORDS];
static uint32_t chunk_used[ARENA_CHUNKS];   /* granules allocated in each chunk */
static uint32_t chunk_heap[ARENA_CHUNKS];   /* of those, the process heap's */
static uint32_t chunk_own[ARENA_CHUNKS];    /* of those, the process's own blocks, which may stay when the guest's programs are gone */
static uint64_t arena_used;                  /* granules allocated */
static uint32_t heap_waiters;                /* threads in ps5wl_gpud_heap_wait */
static _Atomic(pthread_t) chunk_thread;      /* the one that takes in the guest's chunks */
static bool heap_kept;                       /* gpud_guest_heap_keep */

/* common/bigheap/ps5wl_heap_route.h; absent where the heap is libc's (host tests, the test bed) */
extern void *ps5wl_device_malloc(size_t size) __attribute__((weak));
extern void ps5wl_device_heap_idle(void) __attribute__((weak));

/* The process heap takes and gives back memory here from inside malloc and free (ps5wl_gpud_heap_place), so nothing may allocate, free or log while
 * arena_lock is held, and no lock may be taken under it that is held around an allocation elsewhere (claims_lock, imports_lock). */

/* Called with arena_lock held: how many chunks are missing in the first row of arena_demand places without an allocation, and the first of them. */
static uint32_t arena_missing(uint32_t *place)
{
    uint32_t row = 0;
    for (uint32_t i = 0; arena_demand && i < ARENA_CHUNKS; i++) {
        row = chunk_used[i] ? 0 : row + 1;
        if (row < arena_demand) continue;
        uint32_t missing = 0;
        for (uint32_t k = i + 1; k-- > i + 1 - row;)
            if (!chunk_present[k]) {
                missing++;
                *place = k;
            }
        return missing;
    }
    return 0;
}

/* Called with arena_lock held.  The need of a request that waits is followed at once. */
static void arena_update_wanted(void)
{
    uint32_t want = arena_busy + arena_slack, place;
    if (want < ARENA_INITIAL && arena_slack == ARENA_SLACK) want = ARENA_INITIAL;
    const uint32_t missing = arena_missing(&place);
    if (missing && arena_present + missing > want) want = arena_present + missing;
    if (want > ARENA_CHUNKS) want = ARENA_CHUNKS;
    const uint32_t raise = missing || arena_present < arena_busy + arena_slack / 2 ? 1 : ARENA_RAISE;
    if (want >= arena_wanted + raise || want + ARENA_LOWER <= arena_wanted) {
        arena_wanted = want;
        pthread_cond_broadcast(&arena_wanted_cond);
    }
}

/* Called with arena_changing set by this thread, without the lock. */
static int arena_reserve(void)
{
    if (arena_base) return 0;
    void *base = NULL;
    /* an allocation's alignment inside the arena is its VA alignment */
    const int rc = be_reserve((uint64_t)ARENA_CHUNKS * GPUD_GUEST_CHUNK, ARENA_ALIGN, &base);
    if (!rc) arena_base = base;
    return rc == ENODEV || !rc ? rc : ENOMEM;
}

uint32_t gpud_guest_pool_wanted(void)
{
    pthread_mutex_lock(&arena_lock);
    const uint32_t wanted = arena_wanted;
    pthread_mutex_unlock(&arena_lock);
    return wanted;
}

static struct timespec deadline_in(unsigned ms)
{
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += ms / 1000;
    until.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L) { until.tv_sec++; until.tv_nsec -= 1000000000L; }
    return until;
}

uint32_t gpud_guest_pool_wait_wanted(uint32_t seen, unsigned timeout_ms, bool *settled)
{
    if (ps5wl_device_heap_idle) ps5wl_device_heap_idle();   /* the pages of devices that ended go back first */
    const struct timespec until = deadline_in(timeout_ms);
    pthread_mutex_lock(&arena_lock);
    int rc = 0;
    while (arena_wanted == seen && !rc)
        rc = pthread_cond_timedwait(&arena_wanted_cond, &arena_lock, &until);
    const uint32_t wanted = arena_wanted;
    *settled = arena_present == wanted || arena_stuck;
    pthread_mutex_unlock(&arena_lock);
    return wanted;
}

/* Called with arena_lock held: where the next chunk goes, in the row a request waits for or as low as it can; ARENA_CHUNKS: nowhere. */
static uint32_t arena_place(void)
{
    uint32_t place;
    if (arena_missing(&place)) return place;
    /* a place may be missing and yet used: gpud_guest_heap_keep */
    for (place = 0; place < ARENA_CHUNKS && (chunk_present[place] || chunk_used[place]); place++) ;
    return place;
}

int gpud_guest_pool_give(uint32_t id, const struct gpud_guest_run *runs, uint32_t nruns)
{
    uint64_t bytes;
    if (id >= ARENA_CHUNKS || runs_bytes(runs, nruns, &bytes) || bytes != GPUD_GUEST_CHUNK) return EINVAL;
    atomic_store(&chunk_thread, pthread_self());
    struct gpud_guest_run *copy = malloc(nruns * sizeof(*copy));
    if (!copy) return ENOMEM;
    memcpy(copy, runs, nruns * sizeof(*copy));
    qsort(copy, nruns, sizeof(*copy), run_order);   /* the claims and their release take the runs in address order */
    pthread_mutex_lock(&arena_lock);
    const uint32_t index = arena_place();
    int rc = arena_stuck ? EIO : arena_changing ? EBUSY : place_of[id] || index == ARENA_CHUNKS ? EINVAL : 0;
    if (!rc) arena_changing = true;
    pthread_mutex_unlock(&arena_lock);
    if (rc) {
        free(copy);
        return rc;
    }
    rc = arena_reserve();
    if (!rc) rc = claims_add(copy, nruns);
    if (rc) {
        pthread_mutex_lock(&arena_lock);
        arena_changing = false;
        pthread_mutex_unlock(&arena_lock);
        free(copy);
        return rc;
    }
    uint8_t *at = arena_base + (uint64_t)index * GPUD_GUEST_CHUNK;
    atomic_fetch_add_explicit(&creating, 1, memory_order_acq_rel);
    atomic_fetch_add_explicit(&mapped_bytes, GPUD_GUEST_CHUNK, memory_order_relaxed);   /* before the first page is placed */
    rc = place_runs(at, runs, nruns);
    if (rc && rc != EIO) {
        atomic_fetch_sub_explicit(&mapped_bytes, GPUD_GUEST_CHUNK, memory_order_relaxed);
        claims_remove(copy, nruns);
    }
    pthread_mutex_lock(&arena_lock);
    arena_changing = false;
    atomic_fetch_sub_explicit(&creating, 1, memory_order_acq_rel);
    if (!rc) {
        chunk_present[index] = true;
        chunk_id[index] = id;
        place_of[id] = index + 1;
        chunk_runs[index] = copy;
        chunk_nruns[index] = nruns;
        copy = NULL;
        arena_present++;
        if (arena_top <= index) arena_top = index + 1;
        pthread_cond_broadcast(&arena_grown_cond);
    } else if (rc == EIO) {
        arena_stuck = true;    /* the chunk's pages stay counted and claimed */
    }
    arena_update_wanted();
    pthread_mutex_unlock(&arena_lock);
    free(copy);
    return rc;
}

int gpud_guest_pool_take(uint32_t *id, uint32_t spare)
{
    const bool any = *id == GPUD_GUEST_CHUNK_ANY;
    if (!any && *id >= ARENA_CHUNKS) return EINVAL;
    pthread_mutex_lock(&arena_lock);
    uint32_t index;
    if (any) {
        arena_slack = spare < ARENA_SLACK ? spare : ARENA_SLACK;
        arena_update_wanted();
        /* the last one, so that the arena becomes dense again; none while a request waits for a row of them */
        for (index = arena_present > arena_busy + arena_slack && !arena_demand ? arena_top : 0; index && (!chunk_present[index - 1] || chunk_used[index - 1]); index--) ;
        if (!index) {
            if (arena_wanted < arena_present) {     /* the guest has all it gets: what it holds is right */
                arena_wanted = arena_present;
                pthread_cond_broadcast(&arena_wanted_cond);
            }
            pthread_mutex_unlock(&arena_lock);
            return EBUSY;
        }
        *id = chunk_id[--index];
    } else if (!place_of[*id]) {
        pthread_mutex_unlock(&arena_lock);
        return EINVAL;
    } else {
        index = place_of[*id] - 1;
    }
    /* kept: only the process heap's blocks are left in it, and they stay where they are (gpud_guest_heap_keep) */
    const bool kept = heap_kept && chunk_used[index] && chunk_used[index] == chunk_heap[index];
    int rc = arena_stuck ? EIO : arena_changing ? EBUSY : !chunk_present[index] ? EINVAL : chunk_used[index] && !kept ? EBUSY : 0;
    if (!rc) {
        chunk_present[index] = false;     /* no allocation can reach it any more */
        arena_present--;
        if (chunk_used[index]) arena_busy--;
        while (arena_top && !chunk_present[arena_top - 1]) arena_top--;
        arena_changing = true;
    }
    uint8_t *at = arena_base + (uint64_t)index * GPUD_GUEST_CHUNK;
    pthread_mutex_unlock(&arena_lock);
    if (rc) return rc;
    rc = !kept && be_unmap(at, GPUD_GUEST_CHUNK, true) ? EIO : 0;
    struct gpud_guest_run *const runs = chunk_runs[index];   /* arena_changing: this thread's alone */
    if (!rc) {
        atomic_fetch_sub_explicit(&mapped_bytes, GPUD_GUEST_CHUNK, memory_order_relaxed);
        claims_remove(runs, chunk_nruns[index]);
        chunk_runs[index] = NULL;
        place_of[*id] = 0;
    }
    pthread_mutex_lock(&arena_lock);
    arena_changing = false;
    if (rc) arena_stuck = true;   /* the chunk stays mapped (out of the arena) */
    arena_update_wanted();
    pthread_mutex_unlock(&arena_lock);
    if (!rc) free(runs);
    return rc;
}

static bool arena_bit(uint64_t g) { return arena_bits[g / 64] >> (g % 64) & 1; }

/* The last granule in [from, to) that is allocated or in a missing chunk, or `to` when all are free. */
static uint64_t arena_last_blocked(uint64_t from, uint64_t to)
{
    uint64_t g = to;
    while (g > from) {
        const uint64_t chunk = (g - 1) / CHUNK_GRANULES;
        if (!chunk_present[chunk]) return g - 1;
        if (!chunk_used[chunk]) {
            g = chunk * CHUNK_GRANULES > from ? chunk * CHUNK_GRANULES : from;
            continue;
        }
        --g;
        if (arena_bit(g)) return g;
    }
    return to;
}

static void arena_mark(uint64_t first, uint64_t count, bool used)
{
    for (uint64_t g = first; g < first + count; g++) {
        if (used) {
            arena_bits[g / 64] |= UINT64_C(1) << (g % 64);
            arena_busy += !chunk_used[g / CHUNK_GRANULES]++;
        } else {
            arena_bits[g / 64] &= ~(UINT64_C(1) << (g % 64));
            arena_busy -= !--chunk_used[g / CHUNK_GRANULES] && chunk_present[g / CHUNK_GRANULES];
        }
    }
    if (used) arena_used += count;
    else arena_used -= count;
}

/* Called with arena_lock held.  Whether [g, g + need) lies in chunks of the wanted kind alone: with blocks of the process in them, or without. */
static bool arena_kind(uint64_t g, uint64_t need, bool own, uint64_t *bad)
{
    for (uint64_t c = g / CHUNK_GRANULES; c <= (g + need - 1) / CHUNK_GRANULES; c++)
        if ((chunk_own[c] != 0) != own) {
            *bad = (c + 1) * CHUNK_GRANULES - 1;
            return false;
        }
    return true;
}

/* Called with arena_lock held: the first fit, or UINT64_MAX.  The process's own blocks (own) go where others of them are, everything else goes where
 * none are, and either goes anywhere before the guest is asked for more. */
static uint64_t arena_fit(uint64_t need, uint64_t step, bool own)
{
    const uint64_t limit = (uint64_t)arena_top * CHUNK_GRANULES;
    uint64_t bad;
    for (uint64_t g = 0; g + need <= limit; ) {
        if (!arena_kind(g, need, own, &bad)) {
            g = (bad + step) / step * step;
            continue;
        }
        const uint64_t blocked = arena_last_blocked(g, g + need);
        if (blocked == g + need) return g;
        g = (blocked + step) / step * step;
    }
    for (uint64_t g = 0; g + need <= limit; ) {
        const uint64_t blocked = arena_last_blocked(g, g + need);
        if (blocked == g + need) return g;
        g = (blocked + step) / step * step;
    }
    return UINT64_MAX;
}

/* Called with arena_lock held.  The guest is asked for a row of chunks for a request nothing had room for, now. */
static void arena_ask(uint64_t need, uint64_t step)
{
    const uint32_t row = (uint32_t)((need + CHUNK_GRANULES - 1) / CHUNK_GRANULES + (step > CHUNK_GRANULES ? step / CHUNK_GRANULES - 1 : 0));
    if (row > arena_demand) arena_demand = row;
    arena_update_wanted();
}

/* Called with arena_lock held.  A request succeeded, or nobody waits for it any more: the others that wait look again, and ask for what they still need. */
static void arena_asked(void)
{
    if (!arena_demand) return;
    arena_demand = 0;
    pthread_cond_broadcast(&arena_grown_cond);
}

/* ---- the process heap ---- */
int ps5wl_gpud_heap_range(uint64_t bytes, void **base)
{
    if (bytes != ARENA_CHUNKS * GPUD_GUEST_CHUNK) return EINVAL;
    pthread_mutex_lock(&arena_lock);
    int rc = arena_changing ? EBUSY : 0;
    if (!rc) arena_changing = true;
    pthread_mutex_unlock(&arena_lock);
    if (rc) return rc;
    rc = arena_reserve();
    pthread_mutex_lock(&arena_lock);
    arena_changing = false;
    if (!rc) *base = arena_base;
    pthread_mutex_unlock(&arena_lock);
    return rc;
}

#define HEAP_UNIT (UINT64_C(2) << 20)

/* Called with arena_lock held. */
static void heap_mark(uint64_t first, uint64_t count, bool used, bool own)
{
    arena_mark(first, count, used);
    for (uint64_t g = first; g < first + count; g++) {
        chunk_heap[g / CHUNK_GRANULES] += used ? 1u : -1u;
        if (own) chunk_own[g / CHUNK_GRANULES] += used ? 1u : -1u;
    }
}

void *ps5wl_gpud_heap_place(size_t bytes, bool own)
{
    const uint64_t need = bytes / ARENA_GRANULE;
    void *va = NULL;
    pthread_mutex_lock(&arena_lock);
    if (!heap_kept) {
        const uint64_t found = arena_fit(need, HEAP_UNIT / ARENA_GRANULE, own);
        if (found == UINT64_MAX) {
            if (!own) arena_ask(need, HEAP_UNIT / ARENA_GRANULE);   /* the process's own request asks when it waits: something else may still serve it */
        } else {
            heap_mark(found, need, true, own);
            va = arena_base + found * ARENA_GRANULE;
            arena_asked();
            arena_update_wanted();
        }
    }
    pthread_mutex_unlock(&arena_lock);
    return va;
}

void ps5wl_gpud_heap_give_back(void *at, size_t bytes, bool own)
{
    pthread_mutex_lock(&arena_lock);
    heap_mark((uint64_t)((uint8_t *)at - arena_base) / ARENA_GRANULE, bytes / ARENA_GRANULE, false, own);
    pthread_cond_broadcast(&arena_grown_cond);
    arena_update_wanted();
    pthread_mutex_unlock(&arena_lock);
}

bool ps5wl_gpud_heap_feeds(void)
{
    const pthread_t self = pthread_self();
    return pthread_equal(atomic_load(&chunk_thread), self) || pthread_equal(atomic_load(&claims_grower), self);
}

bool ps5wl_gpud_heap_wait(size_t bytes, uint64_t *until)
{
    const bool feeds = ps5wl_gpud_heap_feeds();
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    const uint64_t now = (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
    if (!*until) *until = now + (feeds ? HEAP_FEEDER_MS : HEAP_WAIT_MS) * UINT64_C(1000000);
    if (now >= *until) return false;
    if (feeds) return true;
    const struct timespec end = {(time_t)(*until / 1000000000u), (long)(*until % 1000000000u)};
    const uint64_t step = HEAP_UNIT / ARENA_GRANULE, need = (bytes ? (bytes + HEAP_UNIT - 1) / HEAP_UNIT : 1) * step;
    bool room = false;
    int rc = 0;
    pthread_mutex_lock(&arena_lock);
    heap_waiters++;
    while (!heap_kept && !(room = arena_fit(need, step, true) != UINT64_MAX) && !rc) {
        arena_ask(need, step);
        rc = pthread_cond_timedwait(&arena_grown_cond, &arena_lock, &end);
    }
    if (!--heap_waiters) {
        arena_asked();
        arena_update_wanted();
    }
    pthread_mutex_unlock(&arena_lock);
    return room;
}

void gpud_guest_heap_keep(void)
{
    pthread_mutex_lock(&arena_lock);
    heap_kept = true;
    pthread_cond_broadcast(&arena_grown_cond);
    pthread_mutex_unlock(&arena_lock);
}

static _Thread_local unsigned arena_wait_scope;

void gpud_guest_arena_wait_scope(bool enter)
{
    arena_wait_scope += enter ? 1u : -1u;
}

/* The renderer's lock let go around a wait (vtest.c): NULL when this thread does not hold it or may not let go here.  Never called with arena_lock held. */
extern void *ps5wl_gpud_renderer_wait_begin(void) __attribute__((weak));
extern void ps5wl_gpud_renderer_wait_end(void *token) __attribute__((weak));

EXPORT int ps5wl_arena_alloc(uint64_t size, uint64_t align, void **va)
{
    if (!va || !size || size > (uint64_t)ARENA_CHUNKS * GPUD_GUEST_CHUNK || (align & (align - 1)))
        return EINVAL;
    if (align < ARENA_GRANULE) align = ARENA_GRANULE;
    if (align > ARENA_ALIGN) return EINVAL;
    const uint64_t need = (size + ARENA_GRANULE - 1) / ARENA_GRANULE, step = align / ARENA_GRANULE;
    const struct timespec until = deadline_in(ARENA_WAIT_MS);
    pthread_mutex_lock(&arena_lock);
    uint64_t found = arena_fit(need, step, false);
    int rc = 0;
    void *renderer = NULL;
    while (found == UINT64_MAX && !rc) {
        arena_ask(need, step);
        /* A client's own thread waits for them (gpud_guest_arena_wait_scope), bounded.  An OpenGL client's request runs under the renderer's lock: it
         * waits too, with that lock let go; where it cannot be, the others would wait along, and it fails at once. */
        if (!arena_wait_scope && !renderer) {
            if (!ps5wl_gpud_renderer_wait_begin || !ps5wl_gpud_renderer_wait_end) break;
            pthread_mutex_unlock(&arena_lock);
            renderer = ps5wl_gpud_renderer_wait_begin();
            pthread_mutex_lock(&arena_lock);
            found = arena_fit(need, step, false);
            if (found != UINT64_MAX || !renderer) break;
        }
        rc = pthread_cond_timedwait(&arena_grown_cond, &arena_lock, &until);
        found = arena_fit(need, step, false);
    }
    if (found != UINT64_MAX) {
        arena_mark(found, need, true);
        arena_asked();
        *va = arena_base + found * ARENA_GRANULE;
    }
    arena_update_wanted();
    pthread_mutex_unlock(&arena_lock);
    if (renderer) ps5wl_gpud_renderer_wait_end(renderer);
    return found == UINT64_MAX ? ENOMEM : 0;
}

EXPORT void ps5wl_arena_free(void *va, uint64_t size)
{
    if (!va || !size) return;
    const uint64_t count = (size + ARENA_GRANULE - 1) / ARENA_GRANULE;
    pthread_mutex_lock(&arena_lock);
    const uintptr_t base = (uintptr_t)arena_base, at = (uintptr_t)va;
    if (base && at >= base && !((at - base) % ARENA_GRANULE) &&
        (at - base) / ARENA_GRANULE + count <= (uint64_t)ARENA_CHUNKS * CHUNK_GRANULES)
        arena_mark((at - base) / ARENA_GRANULE, count, false);
    pthread_cond_broadcast(&arena_grown_cond);
    arena_update_wanted();
    pthread_mutex_unlock(&arena_lock);
}

/* ---- a Venus device's own memory ----
 * All of it is guest pages, charged to the guest while the game holds them: blocks of HOST_LARGE or more straight from the arena, smaller ones from the
 * devices' slab over the heap's part of it (common/bigheap).  A small block that has no room there comes from the heap; a large block the arena cannot
 * give fails, there is no heap fallback for one.  Each block has a header just below it. */
#define HOST_LARGE (UINT64_C(64) << 10)
struct host_block {
    void *base;        /* what was allocated */
    uint64_t total;    /* its size */
    uint64_t user;     /* the size asked for */
    uint64_t arena;    /* 1: from the arena */
};

static void *host_place(void *base, uint64_t total, size_t size, size_t align, bool arena)
{
    uint8_t *ptr = (uint8_t *)(((uintptr_t)base + sizeof(struct host_block) + align - 1) & ~(uintptr_t)(align - 1));
    struct host_block *h = (struct host_block *)ptr - 1;
    *h = (struct host_block){base, total, size, arena};
    return ptr;
}

void *gpud_guest_host_alloc(size_t size, size_t align)
{
    if (!size || (align & (align - 1))) return NULL;
    if (align < sizeof(void *) * 2) align = sizeof(void *) * 2;
    const uint64_t total = (uint64_t)size + sizeof(struct host_block) + align;
    if (size >= HOST_LARGE) {
        void *va;
        return ps5wl_arena_alloc(total, align, &va) ? NULL : host_place(va, total, size, align, true);
    }
    void *base = ps5wl_device_malloc ? ps5wl_device_malloc((size_t)total) : malloc((size_t)total);
    return base ? host_place(base, total, size, align, false) : NULL;
}

void gpud_guest_host_free(void *ptr)
{
    if (!ptr) return;
    const struct host_block h = ((struct host_block *)ptr)[-1];
    if (h.arena) ps5wl_arena_free(h.base, h.total);
    else free(h.base);
}

void *gpud_guest_host_realloc(void *ptr, size_t size, size_t align)
{
    if (!ptr) return gpud_guest_host_alloc(size, align);
    if (!size) {
        gpud_guest_host_free(ptr);
        return NULL;
    }
    void *grown = gpud_guest_host_alloc(size, align);
    if (!grown) return NULL;
    const uint64_t user = ((struct host_block *)ptr)[-1].user;
    memcpy(grown, ptr, (size_t)(user < size ? user : size));
    gpud_guest_host_free(ptr);
    return grown;
}

static _Thread_local unsigned device_scope;

void gpud_guest_device_scope(bool enter)
{
    device_scope += enter ? 1u : -1u;
}

EXPORT int ps5wl_arena_device(void)
{
    return device_scope != 0;
}

/* ---- limits ---- */
static atomic_uint_fast64_t game_heap, gl_vram;
static atomic_bool limits_known;

void gpud_guest_set_limits(uint64_t heap, uint64_t vram)
{
    atomic_store_explicit(&game_heap, heap, memory_order_relaxed);
    atomic_store_explicit(&gl_vram, vram, memory_order_relaxed);
    atomic_store_explicit(&limits_known, true, memory_order_release);
}

bool gpud_guest_limits(uint64_t *heap, uint64_t *vram)
{
    if (!atomic_load_explicit(&limits_known, memory_order_acquire)) return false;
    if (heap) *heap = atomic_load_explicit(&game_heap, memory_order_relaxed);
    if (vram) *vram = atomic_load_explicit(&gl_vram, memory_order_relaxed);
    return true;
}

/* ---- the Zink hand-over ---- */
static _Thread_local struct { void *va; uint64_t bytes; bool armed, taken; } storage;
static _Thread_local struct { uint64_t bytes, alignment; bool armed, hit; } probe;

#ifdef PS5WL_PS5
static _Thread_local bool scanout_scope;

void gpud_guest_scanout_scope(bool enter)
{
    scanout_scope = enter;
}

/* Exported from the executable (dynamic symbol): Mesa's Zink resolves it. */
EXPORT int ps5wl_scanout_wanted(void)
{
    return scanout_scope;
}
#endif

void gpud_guest_storage_begin(void *va, uint64_t bytes)
{
    storage.va = va;
    storage.bytes = bytes;
    storage.armed = true;
    storage.taken = false;
}

bool gpud_guest_storage_end(void)
{
    const bool taken = storage.taken;
    storage.armed = storage.taken = false;
    return taken;
}

void gpud_guest_probe_begin(void)
{
    probe.armed = true;
    probe.hit = false;
    probe.bytes = probe.alignment = 0;
}

bool gpud_guest_probe_end(uint64_t *bytes, uint64_t *alignment)
{
    const bool hit = probe.hit;
    *bytes = probe.bytes;
    *alignment = probe.alignment;
    probe.armed = probe.hit = false;
    return hit;
}

EXPORT int ps5wl_storage_take(void **va, uint64_t *bytes)
{
    if (!storage.armed || storage.taken) return 0;
    storage.taken = true;
    *va = storage.va;
    *bytes = storage.bytes;
    return 1;
}

EXPORT int ps5wl_storage_probe(uint64_t required_bytes, uint64_t alignment)
{
    if (!probe.armed || probe.hit) return 0;
    probe.hit = true;
    probe.bytes = required_bytes;
    probe.alignment = alignment;
    return 1;
}
