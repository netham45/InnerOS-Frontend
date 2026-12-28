/* The process heap over guest pages: common/bigheap (router, slabs, page heaps) with the real arena (core/gpud_guest.c) behind it, a small flexible heap
 * and a thread that gives and takes pool chunks as the guest's driver does.  malloc and free of this program and of gpud_guest.c are the router's
 * (-Wl,--wrap), as on the console, so a lock held around an allocation that needs the arena hangs here.
 *  - with flexible memory full, the heap goes on in guest pages, also for the arena's own bookkeeping
 *  - twelve shader compiles get their memory while the drivers hold more than the arena's first 2 GiB, faster than the guest brings chunks (Steam's rebuild
 *    of Borderlands 4's shaders ended the compositor there: malloc returned NULL)
 *  - a game's device memory (small blocks, eight threads) lies in guest pages and comes back to the guest within a second of its end, while blocks of the
 *    process that were made in between stay
 *  - at the end of a session the chunks with only such blocks in them are taken back, and the blocks keep their bytes
 * `starved`: no chunk comes and malloc waits, but not on the thread that brings the chunks nor on the one that holds the renderer's lock; `starved-large`:
 * nor for a request larger than the one unit that is free; `starved-slow`: chunks come for longer than malloc waits, others take every one, and it goes on */
#define _GNU_SOURCE
#include "gpud_guest.h"
#include "ps5wl_bigheap.h"
#include "ps5wl_gpu_guest.h"
#include "ps5wl_gpud.h"
#include "ps5wl_heap_route.h"
#include "ps5wl_slab.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0     /* FreeBSD: no page is reserved before it is touched anyway */
#endif

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); _exit(1); } } while (0)
#define MIB (UINT64_C(1) << 20)
#define CHUNKS 2048u
#define FLEXIBLE (24 * MIB)
#define FLEXIBLE_FLOOR (8 * MIB)

/* ---- the heaps, wired as compositor/src/backend/ps5/alloc_site.c does ---- */
static int fl_reserve(size_t len, void **base)
{
    char *raw = mmap(NULL, len + PS5WL_BIGHEAP_UNIT, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (raw == MAP_FAILED) return -1;
    *base = (void *)(((uintptr_t)raw + PS5WL_BIGHEAP_UNIT - 1) & ~(uintptr_t)(PS5WL_BIGHEAP_UNIT - 1));
    return 0;
}
static atomic_size_t fl_used;
static int fl_commit(void *at, size_t len, uint64_t *cookie)
{
    *cookie = 0;
    const size_t used = atomic_load(&fl_used) + len;
    if (used > FLEXIBLE - FLEXIBLE_FLOOR / 2 || (used > FLEXIBLE - FLEXIBLE_FLOOR && !ps5wl_gpud_heap_urgent())) return -1;
    atomic_fetch_add(&fl_used, len);
    return mprotect(at, len, PROT_READ | PROT_WRITE);
}
static int fl_decommit(void *at, size_t len, uint64_t cookie)
{
    (void)cookie;
    atomic_fetch_sub(&fl_used, len);
    return mmap(at, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == at ? 0 : -1;
}
static const struct ps5wl_bigheap_backend flexible = {.reserve = fl_reserve, .commit = fl_commit, .decommit = fl_decommit};

static void *span_alloc(size_t bytes)
{
    void *span = ps5wl_bigheap_alloc(ps5wl_bigheap_flexible, bytes, bytes);
    return span ? span : ps5wl_bigheap_alloc(ps5wl_bigheap_guest, bytes, bytes);
}
static void span_free(void *span)
{
    if (!ps5wl_bigheap_free(ps5wl_bigheap_flexible, span)) (void)ps5wl_bigheap_free(ps5wl_bigheap_guest, span);
}
static const struct ps5wl_slab_spans spans = {span_alloc, span_free};
void ps5wl_heap_route_start(void)
{
    (void)ps5wl_bigheap_init(ps5wl_bigheap_flexible, &flexible, FLEXIBLE, FLEXIBLE);
    (void)ps5wl_slab_init(640 * MIB, &spans);
}

static atomic_uint waits;
bool ps5wl_heap_route_wait(size_t size, uint64_t *until)
{
    atomic_fetch_add(&waits, 1);
    return ps5wl_bigheap_enabled(ps5wl_bigheap_guest) && ps5wl_gpud_heap_wait(size, until);
}
static _Thread_local bool renderer_held;
bool ps5wl_gpud_renderer_held(void);
bool ps5wl_gpud_renderer_held(void) { return renderer_held; }

static int gu_reserve(size_t len, void **base) { return ps5wl_gpud_heap_range(len, base); }
static void *gu_place(size_t len) { return ps5wl_gpud_heap_place(len, true); }
static int gu_decommit(void *at, size_t len, uint64_t cookie) { (void)cookie; ps5wl_gpud_heap_give_back(at, len, true); return 0; }
static const struct ps5wl_bigheap_backend guest = {.reserve = gu_reserve, .decommit = gu_decommit, .place = gu_place};
static void *de_place(size_t len) { return ps5wl_gpud_heap_place(len, false); }
static int de_decommit(void *at, size_t len, uint64_t cookie) { (void)cookie; ps5wl_gpud_heap_give_back(at, len, false); return 0; }
static const struct ps5wl_bigheap_backend device = {.reserve = gu_reserve, .decommit = de_decommit, .place = de_place};
static void *dev_alloc(size_t bytes) { return ps5wl_bigheap_alloc(ps5wl_bigheap_device, bytes, bytes); }
static void dev_free(void *span) { (void)ps5wl_bigheap_free(ps5wl_bigheap_device, span); }
static const struct ps5wl_slab_spans dev_spans = {dev_alloc, dev_free};

void *__wrap_malloc(size_t n) { return ps5wl_malloc(n); }
void *__wrap_calloc(size_t c, size_t n) { return ps5wl_calloc(c, n); }
void *__wrap_realloc(void *p, size_t n) { return ps5wl_realloc(p, n); }
void __wrap_free(void *p) { ps5wl_free(p); }
size_t __wrap_malloc_usable_size(void *p) { return ps5wl_malloc_usable_size(p); }

static double since(const struct timespec *t0)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)(t.tv_sec - t0->tv_sec) + (double)(t.tv_nsec - t0->tv_nsec) / 1e9;
}
static void nap(void) { nanosleep(&(struct timespec){0, 20 * 1000 * 1000}, NULL); }

/* A block for a thread that must not wait for chunks. */
static void no_wait_block(size_t bytes)
{
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    void *p = malloc(bytes);
    CHECK(p && since(&t0) < 1.0);
    memset(p, 1, bytes);
}

/* ---- the guest's pool driver ---- */
static bool given[CHUNKS];
static atomic_bool pool_stop, starving, pool_turn;
static bool starve_large;       /* the requests need two units side by side, and one alone is free */
static bool starve_slow;        /* and chunks come one by one, each taken at once */

static void give_chunk(uint32_t i)
{
    struct gpud_guest_run runs[4];
    for (uint32_t r = 0; r < 4; r++) runs[r] = (struct gpud_guest_run){i * GPUD_GUEST_CHUNK + (3 - r) * GPUD_GUEST_CHUNK / 4, GPUD_GUEST_CHUNK / 4};
    CHECK(gpud_guest_pool_give(i, runs, 4) == 0);
    given[i] = true;
}

static void *pool_main(void *unused)
{
    (void)unused;
    uint32_t wanted = gpud_guest_pool_wanted(), have = 0;
    void *book = NULL;      /* the thread needs memory of its own while the others wait for the chunks it brings */
    while (!atomic_load(&pool_stop)) {
        if (atomic_load(&starving)) {
            nap();
            if (!atomic_load(&pool_turn)) continue;
            for (uint32_t i = 0, slow = starve_slow ? 26 : 0; slow; i++) {
                if (given[i]) continue;
                void *taken;
                give_chunk(i);
                CHECK(ps5wl_arena_alloc(GPUD_GUEST_CHUNK, GPUD_GUEST_CHUNK, &taken) == 0);
                have++, slow--;
                usleep(500 * 1000);
            }
            if (!starve_large) no_wait_block(3 * MIB / 2);     /* too large for what the last one left of its unit */
            atomic_store(&starving, false);
        }
        for (uint32_t i = 0; i < CHUNKS && have < wanted && !atomic_load(&starving); i++) {
            if (given[i]) continue;
            give_chunk(i);
            if (++have % 8 == 0) {
                free(book);
                CHECK((book = malloc(MIB)));
            }
        }
        for (uint32_t id; id = GPUD_GUEST_CHUNK_ANY, have > wanted && gpud_guest_pool_take(&id, 96) == 0;) {
            CHECK(given[id]);
            given[id] = false;
            have--;
        }
        bool settled;
        wanted = gpud_guest_pool_wait_wanted(wanted, 50, &settled);
    }
    free(book);
    return NULL;
}

/* ---- blocks that know what they hold ---- */
struct block { unsigned char *p; size_t n; unsigned char tag; };
static void block_fill(struct block *b, void *p, size_t n, unsigned char tag)
{
    CHECK(p);
    *b = (struct block){p, n, tag};
    memset(p, tag, n);
}
static void block_check(const struct block *b)
{
    for (size_t i = 0; i < b->n; i += 61) CHECK(b->p[i] == b->tag);
    CHECK(b->p[b->n - 1] == b->tag);
}

#define THREADS 8u
#define GAME_BLOCKS 6000u
#define OWN_BLOCKS 40u
struct game { struct block *dev; struct block own[OWN_BLOCKS]; unsigned seed; };

static size_t some_size(unsigned *seed)
{
    const unsigned r = rand_r(seed);
    return r % 8 ? 16 + r % 3000 : 3000 + r % 60000;
}

static void *game_main(void *arg)
{
    struct game *g = arg;
    for (unsigned i = 0; i < GAME_BLOCKS; i++) {
        const size_t n = some_size(&g->seed);
        block_fill(&g->dev[i], gpud_guest_host_alloc(n, 16), n, (unsigned char)(i * 7 + 1));
        if (i % 3 == 0) {   /* objects come and go while a game loads */
            const unsigned k = (unsigned)rand_r(&g->seed) % (i + 1);
            block_check(&g->dev[k]);
            gpud_guest_host_free(g->dev[k].p);
            const size_t m = some_size(&g->seed);
            block_fill(&g->dev[k], gpud_guest_host_alloc(m, 64), m, (unsigned char)(k * 5 + 3));
        }
        if (i % (GAME_BLOCKS / OWN_BLOCKS) == 0) {
            const unsigned k = i / (GAME_BLOCKS / OWN_BLOCKS);
            const size_t m = 100 + 1500 * k;
            block_fill(&g->own[k], malloc(m), m, (unsigned char)(k + 100));
        }
    }
    for (unsigned i = 0; i < GAME_BLOCKS; i++) block_check(&g->dev[i]);
    return NULL;
}

/* Steam rebuilds a game's shaders */
#define COMPILES 12u
#define COMPILE_BLOCKS 320u
#define DRIVER_BLOCKS 44u     /* of 64 MiB */
static void *compile_main(void *arg)
{
    struct block *b = arg;
    for (unsigned i = 0; i < COMPILE_BLOCKS; i++) {
        const size_t n = i % 2 ? 128 << 10 : 40000;
        block_fill(&b[i], malloc(n), n, (unsigned char)(i + 1));
    }
    for (unsigned i = 0; i < COMPILE_BLOCKS; i++) {
        block_check(&b[i]);
        free(b[i].p);
    }
    return NULL;
}
static void rebuild_shaders(void)
{
    static struct block blocks[COMPILES][COMPILE_BLOCKS];
    void *driver[DRIVER_BLOCKS];
    gpud_guest_arena_wait_scope(true);
    for (unsigned i = 0; i < DRIVER_BLOCKS; i++) CHECK(ps5wl_arena_alloc(64 * MIB, 0, &driver[i]) == 0);
    gpud_guest_arena_wait_scope(false);
    pthread_t th[COMPILES];
    for (unsigned i = 0; i < COMPILES; i++) CHECK(!pthread_create(&th[i], NULL, compile_main, blocks[i]));
    for (unsigned i = 0; i < COMPILES; i++) pthread_join(th[i], NULL);
    for (unsigned i = 0; i < DRIVER_BLOCKS; i++) ps5wl_arena_free(driver[i], 64 * MIB);
    ps5wl_bigheap_flush(ps5wl_bigheap_guest);
}

static atomic_bool eaten;
static void *eat_main(void *unused)
{
    (void)unused;
    while (!atomic_load(&waits)) CHECK(malloc(starve_large ? 3 * MIB : MIB));
    atomic_store(&eaten, true);
    return NULL;
}
static int starved(void)
{
    void *row[3];
    for (unsigned i = 0; i < 3; i++) CHECK(ps5wl_arena_alloc(2 * MIB, 2 * MIB, &row[i]) == 0);
    atomic_store(&starving, true);
    atomic_store(&waits, 0);
    pthread_t eater;
    CHECK(!pthread_create(&eater, NULL, eat_main, NULL));
    while (!atomic_load(&waits)) nap();
    if (starve_large && !starve_slow) ps5wl_arena_free(row[1], 2 * MIB);
    nap();
    CHECK(!atomic_load(&eaten));
    if (starve_slow) goto feed;
    renderer_held = true;
    no_wait_block(starve_large ? 3 * MIB : 3 * MIB / 2);
    CHECK(ps5wl_gpud_heap_urgent());
    /* a 4K picture and a larger one, too much for the reserve: the others don't wait 10 s for the lock */
    const size_t pictures[] = {3840 * 2160 * 4, 40 * MIB};
    for (unsigned i = 0; i < 2; i++) {
        struct timespec t0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        CHECK(!malloc(pictures[i]) && since(&t0) < 1.5);
    }
    renderer_held = false;
    CHECK(!ps5wl_gpud_heap_urgent());     /* its next blocks are ordinary ones */
    CHECK(!atomic_load(&eaten));
feed:
    atomic_store(&pool_turn, true);
    pthread_join(eater, NULL);
    puts("heap-guest starved ok");
    fflush(stdout);
    _exit(0);
}

int main(int argc, char **argv)
{
    alarm(120);   /* a lock held around an allocation hangs */
    char path[] = "heap-guest-memXXXXXX";
    const int fd = mkstemp(path);
    CHECK(fd >= 0 && !ftruncate(fd, (off_t)(CHUNKS * GPUD_GUEST_CHUNK)));
    setenv(GPUD_GUEST_MEM_ENV, path, 1);
    CHECK(gpud_guest_backend_ready());
    unlink(path);

    static struct block fill[256];
    unsigned nfill = 0;
    /* before there is a guest the heap is flexible memory alone */
    for (; nfill < 256; nfill++) {
        void *p = malloc(512 << 10);
        if (!p) break;
        CHECK(ps5wl_bigheap_owns(ps5wl_bigheap_flexible, p));
        block_fill(&fill[nfill], p, 512 << 10, (unsigned char)(nfill + 1));
    }
    CHECK(nfill > 16 && nfill < 256);
    free(fill[--nfill].p);   /* room for the first chunk's bookkeeping, as there is at boot */
    ps5wl_bigheap_flush(ps5wl_bigheap_flexible);

    CHECK(ps5wl_bigheap_init(ps5wl_bigheap_guest, &guest, PS5WL_BIGHEAP_GUEST_RANGE, PS5WL_BIGHEAP_GUEST_RANGE));
    CHECK(ps5wl_bigheap_init(ps5wl_bigheap_device, &device, PS5WL_BIGHEAP_GUEST_RANGE, PS5WL_BIGHEAP_GUEST_RANGE));
    CHECK(ps5wl_slab_device_init(2048 * MIB, &dev_spans));
    pthread_t pool;
    CHECK(!pthread_create(&pool, NULL, pool_main, NULL));
    while (gpud_guest_mapped_bytes() < 256 * MIB) nap();
    starve_slow = argc > 1 && !strcmp(argv[1], "starved-slow");
    starve_large = starve_slow || (argc > 1 && !strcmp(argv[1], "starved-large"));
    if (starve_large || (argc > 1 && !strcmp(argv[1], "starved"))) return starved();

    /* flexible memory is full: the process's own blocks go on in guest pages */
    struct block big;
    void *p = malloc(9 * MIB);
    CHECK(p && ps5wl_bigheap_owns(ps5wl_bigheap_guest, p));
    block_fill(&big, p, 9 * MIB, 0x5b);
    /* the desktop's wallpaper: 3940x2160, its upload was refused with any amount of memory free */
    struct block picture;
    p = malloc(34041600);
    CHECK(p && ps5wl_bigheap_owns(ps5wl_bigheap_guest, p));
    block_fill(&picture, p, 34041600, 0x3b);
    block_check(&picture);
    free(p);
    static struct block small[2000];
    unsigned in_guest = 0;
    for (unsigned i = 0; i < 2000; i++) {
        block_fill(&small[i], malloc(700), 700, (unsigned char)(i + 9));
        in_guest += ps5wl_bigheap_owns(ps5wl_bigheap_guest, small[i].p);
    }
    CHECK(in_guest > 500);
    rebuild_shaders();
    while (gpud_guest_mapped_bytes() != (uint64_t)gpud_guest_pool_wanted() * GPUD_GUEST_CHUNK) nap();
    const uint64_t before = gpud_guest_mapped_bytes();

    /* a game */
    static struct game games[THREADS];
    pthread_t th[THREADS];
    for (unsigned i = 0; i < THREADS; i++) {
        games[i].dev = mmap(NULL, GAME_BLOCKS * sizeof(struct block), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        games[i].seed = i + 1;
        CHECK(!pthread_create(&th[i], NULL, game_main, &games[i]));
    }
    for (unsigned i = 0; i < THREADS; i++) pthread_join(th[i], NULL);
    struct ps5wl_slab_stats ds;
    ps5wl_slab_device_stats(&ds);
    const uint64_t during = gpud_guest_mapped_bytes(), held_by_game = ds.span_live * PS5WL_SLAB_SPAN;
    if (during <= before) fprintf(stderr, "pool %llu MiB before the game, %llu during\n", (unsigned long long)(before >> 20), (unsigned long long)(during >> 20));
    CHECK(held_by_game > 100 * MIB && during > before);
    uint64_t outside = 0;   /* device blocks that had no room in guest pages */
    for (unsigned i = 0; i < THREADS; i++)
        for (unsigned k = 0; k < GAME_BLOCKS; k++) outside += !ps5wl_bigheap_owns(ps5wl_bigheap_device, games[i].dev[k].p);

    /* it ends */
    for (unsigned i = 0; i < THREADS; i++)
        for (unsigned k = 0; k < GAME_BLOCKS; k++) {
            block_check(&games[i].dev[k]);
            gpud_guest_host_free(games[i].dev[k].p);
        }
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    do {
        nap();
        ps5wl_slab_device_stats(&ds);
    } while ((ds.span_live || gpud_guest_mapped_bytes() > before + 64 * MIB) && since(&t0) < 5);
    const double back = since(&t0);
    printf("game: device slab %llu MiB, pool %llu MiB before, %llu during, %llu after %.2f s; %llu device blocks outside guest pages\n",
           (unsigned long long)(held_by_game >> 20), (unsigned long long)(before >> 20), (unsigned long long)(during >> 20),
           (unsigned long long)(gpud_guest_mapped_bytes() >> 20), back, (unsigned long long)outside);
    fflush(stdout);
    CHECK(back < 1.0 && ds.alloc_n == ds.free_n && ds.span_live == 0);
    for (unsigned i = 0; i < THREADS; i++)
        for (unsigned k = 0; k < OWN_BLOCKS; k++) block_check(&games[i].own[k]);

    /* the session ends: nothing of a guest program is left, the process's own blocks are */
    atomic_store(&pool_stop, true);
    pthread_join(pool, NULL);
    void *arena;   /* what is not the heap's has to go first */
    CHECK(ps5wl_arena_alloc(MIB, 0, &arena) == 0);
    unsigned busy = 0;
    for (uint32_t i = 0; i < CHUNKS; i++)
        if (given[i]) {
            uint32_t id = i;
            const int rc = gpud_guest_pool_take(&id, 0);
            CHECK(rc == 0 || rc == EBUSY);
            busy += rc == EBUSY;
            given[i] = rc == EBUSY;
        }
    CHECK(busy);
    gpud_guest_heap_keep();
    uint32_t held = CHUNKS;
    for (uint32_t i = 0; i < CHUNKS; i++)
        if (given[i]) {
            uint32_t id = i;
            const int rc = gpud_guest_pool_take(&id, 0);
            CHECK(rc == 0 || (rc == EBUSY && held == CHUNKS));
            if (rc) held = i;
        }
    CHECK(held < CHUNKS);
    ps5wl_arena_free(arena, MIB);
    CHECK(gpud_guest_pool_take(&held, 0) == 0 && gpud_guest_mapped_bytes() == 0);

    block_check(&big);
    for (unsigned i = 0; i < 2000; i++) block_check(&small[i]);
    for (unsigned i = 0; i < THREADS; i++)
        for (unsigned k = 0; k < OWN_BLOCKS; k++) {
            block_check(&games[i].own[k]);
            free(games[i].own[k].p);
        }
    for (unsigned i = 0; i < 2000; i++) free(small[i].p);
    free(big.p);
    for (unsigned i = 0; i < nfill; i++) {
        block_check(&fill[i]);
        free(fill[i].p);
    }
    p = malloc(MIB);   /* and what the heap takes now is flexible memory */
    CHECK(p && ps5wl_bigheap_owns(ps5wl_bigheap_flexible, p));
    puts("heap-guest ok");
    fflush(stdout);
    _exit(0);
}
