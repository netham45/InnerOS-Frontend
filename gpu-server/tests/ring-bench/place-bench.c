/* A model of the Venus ring thread against competing vCPU threads, for the CPU placement question (core/venus_place.c) and the "compact arena" question.
 *
 *   place-bench <free|pin|pin-excl|pin-set> <scatter|slab|compact> <competitors> <seconds> [fifo]
 *
 * The ring thread replays frames of commands.  A command is what the host side of a Venus command costs in cache terms: one slot of the object table, the object
 * (a wrapper of 96 bytes) and the driver's struct it names (192 bytes, two lines), a store into the object, ~100 ns of arithmetic.  A frame references a random subset
 * of the objects, so most of a frame's lines were last touched a frame ago.  Between batches of 32 commands the thread sleeps 20 us (the guest has not written the next
 * batch yet), which is when the scheduler may move it or another thread may use its core and L2.  scatter: the objects are allocated one at a time between random
 * junk allocations (the SDK heap after hours); slab: objects in one array and driver structs in another (what size-class slabs give); compact: one arena, the object and its driver struct adjacent, in creation order.
 *
 * Competitors are the guest's vCPU threads: 3 MiB of private data walked at random for 400 us, asleep for 200 us.
 * free: nothing is pinned.  pin: the ring is pinned to one SMT pair (CPUs RING_A and RING_B; competitors may still use them).  pin-excl: as pin and the competitors are
 * kept off the pair (what gpud cannot do on the console: it cannot narrow the guest's threads).
 * Output: per-command ns (mean / p50 / p99 over batches), migrations per 1000 batches, batches run. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

#ifndef RING_A
#define RING_A 5
#define RING_B 13
#endif
#define NOBJ 30000
#define FRAME_OBJS 4000
#define CMDS_PER_FRAME 11000
#define BATCH 32

struct obj { uint64_t id, refs, driver_off; uint64_t pad[9]; };       /* 96 bytes */
struct drv { uint64_t a[24]; };                                      /* 192 bytes */

static struct obj **table;
static int layout_slab;     /* objects in one contiguous array, driver structs in another (size-class slabs): adjacent in creation order only within a class */
static atomic_int stop;
static int ncpus_online;

static uint64_t rng_state = 88172645463325252ull;
static inline uint64_t rnd(void) { rng_state ^= rng_state << 13; rng_state ^= rng_state >> 7; rng_state ^= rng_state << 17; return rng_state; }

static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec; }

static void build(int compact)
{
    table = calloc(NOBJ, sizeof(*table));
    if (layout_slab) {
        struct obj *os = aligned_alloc(64, (size_t)NOBJ * sizeof(struct obj));
        struct drv *ds = aligned_alloc(64, (size_t)NOBJ * sizeof(struct drv));
        memset(os, 0, (size_t)NOBJ * sizeof(struct obj));
        memset(ds, 0, (size_t)NOBJ * sizeof(struct drv));
        for (int i = 0; i < NOBJ; i++) { os[i].id = i; os[i].driver_off = (uint64_t)(uintptr_t)&ds[i]; table[i] = &os[i]; }
        return;
    }
    if (compact) {
        char *arena = aligned_alloc(64, (size_t)NOBJ * (sizeof(struct obj) + sizeof(struct drv)));
        for (int i = 0; i < NOBJ; i++) {
            struct obj *o = (struct obj *)(arena + (size_t)i * (sizeof(struct obj) + sizeof(struct drv)));
            memset(o, 0, sizeof(*o) + sizeof(struct drv));
            o->id = i;
            o->driver_off = sizeof(struct obj);
            table[i] = o;
        }
        return;
    }
    /* the heap after hours: every object and its driver struct are separate allocations, between others of 16..1500 bytes that stay alive */
    void **junk = calloc((size_t)NOBJ * 6, sizeof(void *));
    size_t nj = 0;
    for (int i = 0; i < NOBJ; i++) {
        for (unsigned k = rnd() % 4; k; k--) junk[nj++] = calloc(1, 16 + rnd() % 1500);
        struct obj *o = calloc(1, sizeof(*o));
        for (unsigned k = rnd() % 4; k; k--) junk[nj++] = calloc(1, 16 + rnd() % 1500);
        struct drv *d = calloc(1, sizeof(*d));
        o->id = i;
        o->driver_off = (uint64_t)(uintptr_t)d;       /* not an offset here: the pointer */
        table[i] = o;
    }
    /* free half of the junk: holes the later allocations (the heap's steady state) fill */
    for (size_t i = 0; i < nj; i += 2) free(junk[i]);
    free(junk);
}

static inline struct drv *drv_of(struct obj *o, int compact)
{
    return compact ? (struct drv *)((char *)o + o->driver_off) : (struct drv *)(uintptr_t)o->driver_off;
}

static int cmp_u32(const void *a, const void *b) { uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b; return x < y ? -1 : x > y; }

struct ring_cfg { int compact, pinned; double seconds; };
static void *ring_thread(void *arg)
{
    struct ring_cfg *cfg = arg;
    prctl(PR_SET_TIMERSLACK, 1, 0, 0, 0);
    size_t cap = 4000000;
    uint32_t *per_cmd = malloc(cap * sizeof(uint32_t));
    size_t nb = 0, migrations = 0;
    int last_cpu = sched_getcpu();
    int frame_ids[FRAME_OBJS];
    uint64_t end = now_ns() + (uint64_t)(cfg->seconds * 1e9), sink = 0;
    uint64_t total_busy = 0;
    while (now_ns() < end) {
        for (int i = 0; i < FRAME_OBJS; i++) frame_ids[i] = (int)(rnd() % NOBJ);
        for (int c = 0; c < CMDS_PER_FRAME; c += BATCH) {
            uint64_t t0 = now_ns();
            for (int k = 0; k < BATCH; k++) {
                struct obj *o = table[frame_ids[rnd() % FRAME_OBJS]];
                struct drv *d = drv_of(o, cfg->compact);
                sink += d->a[0] + d->a[23] + o->refs;
                o->refs++;
                for (int w = 0; w < 40; w++) sink = sink * 6364136223846793005ull + 1442695040888963407ull;   /* ~100 ns */
            }
            uint64_t t1 = now_ns();
            int cpu = sched_getcpu();
            if (cpu != last_cpu) { migrations++; last_cpu = cpu; }
            if (nb < cap) per_cmd[nb++] = (uint32_t)((t1 - t0) / BATCH);
            total_busy += t1 - t0;
            struct timespec ts = { 0, 20000 };
            nanosleep(&ts, NULL);
        }
    }
    qsort(per_cmd, nb, sizeof(uint32_t), cmp_u32);
    printf("ring ns/cmd mean=%.1f p50=%u p99=%u  migrations/1000 batches=%.1f batches=%zu%s\n", (double)total_busy / (nb * BATCH),
           per_cmd[nb / 2], per_cmd[nb * 99 / 100], 1000.0 * migrations / nb, nb, sink == 42 ? "!" : "");
    return NULL;
}

static void *competitor(void *arg)
{
    size_t sz = 3u << 20;
    uint64_t *buf = calloc(1, sz), seed = (uint64_t)(uintptr_t)arg * 2654435761u + 1, sink = 0;
    while (!atomic_load(&stop)) {
        uint64_t t0 = now_ns();
        while (now_ns() - t0 < 400000) {
            for (int i = 0; i < 64; i++) { seed = seed * 6364136223846793005ull + 1; sink += buf[(seed >> 20) % (sz / 8)]++; }
        }
        struct timespec ts = { 0, 200000 };
        nanosleep(&ts, NULL);
    }
    return sink == 1 ? arg : NULL;
}

int main(int argc, char **argv)
{
    if (argc < 5) { fprintf(stderr, "usage: place-bench free|pin|pin-excl scatter|compact competitors seconds [fifo]\n"); return 2; }
    const char *mode = argv[1];
    layout_slab = !strcmp(argv[2], "slab");
    struct ring_cfg cfg = { !strcmp(argv[2], "compact"), strcmp(mode, "free") != 0, atof(argv[4]) };
    int nc = atoi(argv[3]);
    int fifo = argc > 5 && !strcmp(argv[5], "fifo");
    ncpus_online = (int)sysconf(_SC_NPROCESSORS_ONLN);
    build(cfg.compact);

    cpu_set_t pair, others, all;
    CPU_ZERO(&pair); CPU_SET(RING_A, &pair); CPU_SET(RING_B, &pair);
    CPU_ZERO(&all);
    sched_getaffinity(0, sizeof(all), &all);
    others = all;
    CPU_CLR(RING_A, &others); CPU_CLR(RING_B, &others);

    pthread_t comp[64];
    for (int i = 0; i < nc && i < 64; i++) {
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setaffinity_np(&at, sizeof(cpu_set_t), !strcmp(mode, "pin-excl") ? &others : &all);
        pthread_create(&comp[i], &at, competitor, (void *)(uintptr_t)(i + 1));
    }
    pthread_t rt;
    pthread_attr_t at;
    pthread_attr_init(&at);
    if (!strcmp(mode, "pin-set") && getenv("RING_SET")) {      /* a CCX-sized set instead of one pair: RING_SET=2,3,4,5,10,11,12,13 */
        CPU_ZERO(&pair);
        for (char *c = getenv("RING_SET"); *c; ) { CPU_SET(atoi(c), &pair); while (*c && *c != ',') c++; if (*c == ',') c++; }
    }
    if (cfg.pinned) pthread_attr_setaffinity_np(&at, sizeof(pair), &pair);
    if (fifo) {
        struct sched_param sp = { .sched_priority = 10 };
        pthread_attr_setinheritsched(&at, PTHREAD_EXPLICIT_SCHED);
        pthread_attr_setschedpolicy(&at, SCHED_FIFO);
        pthread_attr_setschedparam(&at, &sp);
    }
    if (pthread_create(&rt, &at, ring_thread, &cfg)) { perror("ring"); return 1; }
    pthread_join(rt, NULL);
    atomic_store(&stop, 1);
    for (int i = 0; i < nc && i < 64; i++) pthread_join(comp[i], NULL);
    return 0;
}
