/* Guest pages for the GPU (core/gpud_guest.c) on the host backend: a file stands for the guest's physical memory (GPUD_GUEST_MEM), so a
 * mapping is checked to be the guest's own pages (no copy), the run wire chunk by chunk, the alignment of mappings, refused overlapping
 * hand-overs, memory behind every address near a mapping, the GPU-import holds (RADV's retired call), other pages behind parts of maps in use, and the arena over pool chunks: give and take of any index, holes, the wanted
 * count, busy chunks, a request larger than any free run, and the bounded wait of a client's own thread. */
#define _GNU_SOURCE
#include "gpud_guest.h"
#include "ps5wl_gpu_guest.h"

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define MIB (UINT64_C(1) << 20)
#define GUEST_BYTES (UINT64_C(1536) * MIB)

static int guest_fd;

static uint32_t guest_word(uint64_t addr)
{
    uint32_t value;
    assert(pread(guest_fd, &value, sizeof(value), (off_t)addr) == sizeof(value));
    return value;
}

/* [total, start, n, runs...] for runs[start .. start+n) */
static uint32_t wire(uint32_t *w, const struct gpud_guest_run *runs, uint32_t total, uint32_t start, uint32_t n)
{
    w[0] = total; w[1] = start; w[2] = n;
    for (uint32_t i = 0; i < n; i++) {
        w[3 + 3 * i] = (uint32_t)runs[start + i].addr;
        w[4 + 3 * i] = (uint32_t)(runs[start + i].addr >> 32);
        w[5 + 3 * i] = (uint32_t)runs[start + i].length;
    }
    return 3 + 3 * n;
}

static void test_runs(void)
{
    struct gpud_guest_run runs[200];
    for (uint32_t i = 0; i < 200; i++) runs[i] = (struct gpud_guest_run){(uint64_t)(199 - i) * GPUD_GUEST_PAGE, GPUD_GUEST_PAGE};
    uint32_t w[3 + 3 * 128];
    struct gpud_guest_runs rx = {0};
    assert(gpud_guest_runs_add(&rx, w, wire(w, runs, 200, 0, 128)) == EINPROGRESS);
    assert(gpud_guest_runs_add(&rx, w, wire(w, runs, 200, 128, 72)) == 0);
    assert(rx.total == 200 && rx.runs[199].addr == 0 && rx.runs[0].addr == 199 * GPUD_GUEST_PAGE);
    /* out of order, unaligned, oversized chunk: refused and the set dropped */
    assert(gpud_guest_runs_add(&rx, w, wire(w, runs, 200, 0, 128)) == EINPROGRESS);
    assert(gpud_guest_runs_add(&rx, w, wire(w, runs, 200, 129, 71)) == EINVAL && !rx.runs);
    /* the test bed's runs are the host's 4 KiB frames (/dev/mem): a 4 KiB run is whole, a 2 KiB one is not */
    const struct gpud_guest_run frame = {4096, 4096}, odd = {2048, 4096};
    assert(gpud_guest_runs_add(&rx, w, wire(w, &frame, 1, 0, 1)) == 0 && rx.total == 1 && rx.runs[0].addr == 4096);
    assert(gpud_guest_runs_add(&rx, w, wire(w, &odd, 1, 0, 1)) == EINVAL);
    w[0] = 200; w[1] = 0; w[2] = 129;
    assert(gpud_guest_runs_add(&rx, w, 3 + 3 * 129) == EINVAL);
    gpud_guest_runs_reset(&rx);
}

static void test_maps(void)
{
    /* three scattered runs, back to back in one range: writes land in the guest's pages */
    const struct gpud_guest_run runs[] = {
        {64 * MIB, 2 * MIB}, {8 * MIB, GPUD_GUEST_PAGE}, {100 * MIB + 5 * GPUD_GUEST_PAGE, 3 * GPUD_GUEST_PAGE},
    };
    struct gpud_guest_map *map;
    const uint64_t before = gpud_guest_mapped_bytes();
    assert(gpud_guest_map_create(runs, 3, true, &map) == 0);
    uint8_t *va = gpud_guest_map_va(map);
    assert(!((uintptr_t)va & (2 * MIB - 1)) && gpud_guest_map_bytes(map) == 2 * MIB + 4 * GPUD_GUEST_PAGE);   /* >= 2 MiB: 2 MiB aligned */
    assert(gpud_guest_mapped_bytes() == before + gpud_guest_map_bytes(map));
    *(uint32_t *)(va + 4) = 0x11111111;
    *(uint32_t *)(va + 2 * MIB + 8) = 0x22222222;
    *(uint32_t *)(va + 2 * MIB + GPUD_GUEST_PAGE + 2 * GPUD_GUEST_PAGE) = 0x33333333;
    assert(guest_word(64 * MIB + 4) == 0x11111111);
    assert(guest_word(8 * MIB + 8) == 0x22222222);
    assert(guest_word(100 * MIB + 7 * GPUD_GUEST_PAGE) == 0x33333333);

    /* scattered 4 KiB frames (a guest buffer on a host that backs guest RAM with 4 KiB pages) map back to back too */
    const struct gpud_guest_run frames[] = {{120 * MIB + 4096, 4096}, {121 * MIB + 3 * 4096, 2 * 4096}, {119 * MIB, 4096}};
    struct gpud_guest_map *scattered;
    assert(gpud_guest_map_create(frames, 3, true, &scattered) == 0);
    uint8_t *sva = gpud_guest_map_va(scattered);
    *(uint32_t *)(sva + 8) = 0x44444444;
    *(uint32_t *)(sva + 4096 + 4096 + 12) = 0x55555555;
    *(uint32_t *)(sva + 3 * 4096 + 16) = 0x66666666;
    assert(guest_word(120 * MIB + 4096 + 8) == 0x44444444);
    assert(guest_word(121 * MIB + 4 * 4096 + 12) == 0x55555555);
    assert(guest_word(119 * MIB + 16) == 0x66666666);
    assert(gpud_guest_map_drop(scattered) == 0);

    /* an importer's view: its last drop proves it let go, the pages stay mapped for the creator */
    struct gpud_guest_map *view;
    assert(gpud_guest_map_child(map, &view) == 0 && gpud_guest_map_va(view) == va);
    gpud_guest_map_observe(view);
    gpud_guest_map_observe(map);
    assert(gpud_guest_map_drop(view) == 0);
    assert(gpud_guest_map_state(view) == GPUD_GUEST_UNMAPPED && gpud_guest_map_state(map) == GPUD_GUEST_MAPPED);
    assert(*(volatile uint32_t *)(va + 4) == 0x11111111);
    gpud_guest_map_unobserve(view);
    gpud_guest_map_hold(map);
    assert(gpud_guest_map_drop(map) == 0 && gpud_guest_map_state(map) == GPUD_GUEST_MAPPED);
    assert(gpud_guest_map_drop(map) == 0 && gpud_guest_map_state(map) == GPUD_GUEST_UNMAPPED);
    assert(!gpud_guest_map_try_hold(map));
    assert(gpud_guest_mapped_bytes() == before);
    gpud_guest_map_unobserve(map);
}

/* Every small mapping starts on 64 KiB (any tiled image layout of the GPU), every one of 2 MiB or more on 2 MiB (the guest's large blocks
 * then map with 2 MiB leaves), whatever was mapped before: 16 KiB maps in between must not shift the next one. */
static void test_alignment(void)
{
    struct gpud_guest_map *maps[6];
    for (unsigned i = 0; i < 6; i++) {
        const struct gpud_guest_run run = {200 * MIB + i * 4 * MIB, i % 2 ? 4 * MIB : GPUD_GUEST_PAGE};
        assert(gpud_guest_map_create(&run, 1, true, &maps[i]) == 0);
        const uintptr_t va = (uintptr_t)gpud_guest_map_va(maps[i]);
        assert(!(va & ((i % 2 ? 2 * MIB : 64 << 10) - 1)));
    }
    for (unsigned i = 0; i < 6; i++) assert(gpud_guest_map_drop(maps[i]) == 0);
    /* a large map whose first run starts 192 KiB into a 2 MiB block lies 192 KiB into a 2 MiB block of VA too: VA and guest offset line up.  One that starts
     * 496 KiB into it (a buffer of 1919x1080 in the desktop check) lies on 64 KiB all the same: the driver refuses a texture's storage that does not */
    static const uint64_t starts[][2] = {{192 << 10, 192 << 10}, {496 << 10, 448 << 10}, {GPUD_GUEST_PAGE, 0}};
    for (unsigned i = 0; i < 3; i++) {
        const struct gpud_guest_run off = {232 * MIB + starts[i][0], 4 * MIB};
        struct gpud_guest_map *m;
        assert(gpud_guest_map_create(&off, 1, true, &m) == 0);
        assert(((uintptr_t)gpud_guest_map_va(m) & (2 * MIB - 1)) == starts[i][1]);
        *(volatile uint32_t *)gpud_guest_map_va(m) = 0x77 + i;
        assert(guest_word(off.addr) == 0x77 + i);
        assert(gpud_guest_map_drop(m) == 0);
    }
}

/* A game reads memory it freed and past the end of what it allocated, which on the PS5 must never find a hole.  Around, behind and after a
 * mapping there is always memory, and it is never the guest's pages; then a random load against a model of what each address must hold. */
static void test_stray_reads(void)
{
    const struct gpud_guest_run run = {350 * MIB, 704 << 10};
    struct gpud_guest_map *map, *next;
    assert(gpud_guest_map_create(&run, 1, true, &map) == 0);
    volatile uint32_t *const va = gpud_guest_map_va(map);
    va[0] = 0x704;
    (void)va[0xFF000 / 4];                                               /* SotTR: 316 KiB past the end */
    (void)*(volatile uint32_t *)((uintptr_t)va + 2 * MIB);
    (void)*(volatile uint32_t *)((uintptr_t)va - 4);
    assert(gpud_guest_map_drop(map) == 0);
    assert(va[0] != 0x704);
    va[0] = 0xbad;
    assert(guest_word(run.addr) == 0x704);                               /* a stale write does not reach the guest's page */
    assert(gpud_guest_map_create(&run, 1, true, &next) == 0);            /* the first fit: the same addresses, the guest's page again */
    assert(gpud_guest_map_va(next) == (void *)va && va[0] == 0x704);
    assert(gpud_guest_map_drop(next) == 0);

    enum { SLOTS = 96, STEPS = 20000, SLOT_BYTES = 5 << 20 };
    static struct { struct gpud_guest_map *map; volatile uint32_t *va; uint64_t bytes; uint32_t mark; } slot[SLOTS];
    uint64_t seed = 1;
    for (uint32_t step = 1; step <= STEPS; step++) {
        seed = seed * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
        const unsigned i = (unsigned)(seed >> 33) % SLOTS;
        if (slot[i].map) {
            assert(slot[i].va[0] == slot[i].mark && slot[i].va[slot[i].bytes / 4 - 1] == slot[i].mark);
            assert(gpud_guest_map_drop(slot[i].map) == 0);
            slot[i].map = NULL;
            assert(slot[i].va[0] != slot[i].mark && slot[i].va[slot[i].bytes / 4 - 1] != slot[i].mark);
            continue;
        }
        const uint64_t pages = (seed >> 40) % 3 ? 1 + (seed >> 42) % 40 : 1 + (seed >> 42) % 300;
        const struct gpud_guest_run r = {512 * MIB + (uint64_t)i * SLOT_BYTES + ((seed >> 50) & 3) * GPUD_GUEST_PAGE, pages * GPUD_GUEST_PAGE};
        assert(gpud_guest_map_create(&r, 1, true, &slot[i].map) == 0);
        slot[i].va = gpud_guest_map_va(slot[i].map);
        slot[i].bytes = r.length;
        slot[i].mark = step;
        slot[i].va[0] = slot[i].va[r.length / 4 - 1] = step;
        (void)*(volatile uint8_t *)((uintptr_t)slot[i].va + r.length + 2 * MIB - 1);
    }
    for (unsigned i = 0; i < SLOTS; i++) if (slot[i].map) assert(gpud_guest_map_drop(slot[i].map) == 0);
}

/* A page handed over to the GPU is refused a second time while mapped, within one set or across sets; a window (a dumb scanout) is not
 * a hand-over; a map that fails leaves nothing mapped, counted or claimed. */
/* Blobs of 4 KiB frames (the test bed's guest RAM backed by 4 KiB host pages: one run per frame): 128 maps of 2,048 runs each, handed over
 * from the highest map down and dropped from the lowest up.  Claiming and releasing a run was one memmove of the claim table above it each,
 * quadratic in the runs held: a 64 MiB blob took seconds to give back on the test bed.  The table must still refuse a page that is held. */
static void test_many_runs(void)
{
    enum { MAPS = 128, RUNS = 2048 };
    static struct gpud_guest_run runs[MAPS][RUNS];
    struct gpud_guest_map *maps[MAPS];
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int m = MAPS; m-- > 0; ) {
        for (int r = 0; r < RUNS; r++)   /* [512 MiB, 1536 MiB), one 4 KiB run per page */
            runs[m][r] = (struct gpud_guest_run){512 * MIB + (uint64_t)(m * RUNS + r) * 4096, 4096};
        assert(gpud_guest_map_create(runs[m], RUNS, true, &maps[m]) == 0);
    }
    const struct gpud_guest_run held = {runs[7][100].addr, 4096};
    struct gpud_guest_map *again;
    assert(gpud_guest_map_create(&held, 1, true, &again) == EINVAL);
    for (int m = 0; m < MAPS; m++) assert(gpud_guest_map_drop(maps[m]) == 0);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const double seconds = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    printf("gpud-guest: %d maps of %d 4 KiB runs created and dropped in %.2f s\n", MAPS, RUNS, seconds);
    assert(seconds < 4.0);
    assert(gpud_guest_map_create(&held, 1, true, &again) == 0 && gpud_guest_map_drop(again) == 0);   /* given back */
}

static void test_claims(void)
{
    const struct gpud_guest_run first[] = {{300 * MIB, 64 << 10}};
    const struct gpud_guest_run overlap[] = {{300 * MIB + 48 * 1024, 32 << 10}};
    const struct gpud_guest_run twice[] = {{310 * MIB, 32 << 10}, {310 * MIB + 16 * 1024, 16 << 10}};
    struct gpud_guest_map *a, *b, *w;
    const uint64_t before = gpud_guest_mapped_bytes();
    assert(gpud_guest_map_create(first, 1, true, &a) == 0);
    assert(gpud_guest_map_create(overlap, 1, true, &b) == EINVAL);
    assert(gpud_guest_map_create(twice, 2, true, &b) == EINVAL);
    assert(gpud_guest_map_create(overlap, 1, false, &w) == 0);           /* a window onto the guest's own pages */
    assert(gpud_guest_map_drop(w) == 0);
    assert(gpud_guest_map_drop(a) == 0);
    assert(gpud_guest_map_create(overlap, 1, true, &b) == 0);            /* free again once unmapped */
    assert(gpud_guest_map_drop(b) == 0);
    /* the second run cannot be mapped (an offset past what the file can address): the first is unmapped again, the claims released */
    const struct gpud_guest_run bad[] = {{320 * MIB, 64 << 10}, {UINT64_C(1) << 63, 64 << 10}};
    assert(gpud_guest_map_create(bad, 2, true, &b) != 0);
    assert(gpud_guest_mapped_bytes() == before);
    assert(gpud_guest_map_create(bad, 1, true, &b) == 0 && gpud_guest_map_drop(b) == 0);
}

/* A promise holds: with the page tables down to exactly what was promised, others are refused and every map out of it is made, whatever the sizes
 * and their order; what is given back is there for others again. */
static void test_promise(void)
{
    static const struct { uint64_t addr, length; } maps[] = {
        {340 * MIB + (64 << 10), 2 * MIB}, {350 * MIB, 64 << 10}, {360 * MIB + 31 * (64 << 10), 2 * MIB + (64 << 10)}, {370 * MIB, 192 << 10},
        {380 * MIB + (128 << 10), 3 * MIB}, {390 * MIB, 64 << 10}, {400 * MIB + 7 * (64 << 10), 8 * MIB},
    };
    enum { N = sizeof(maps) / sizeof(maps[0]) };
    struct gpud_guest_map *made[N], *fill[64], *m;
    uint64_t want = 0, fills = 0;
    for (unsigned i = 0; i < N; i++) want += maps[i].length;
    /* no hole is left in what the address slab has grown to: every map below needs new addresses */
    gpud_guest_test_room = 0;
    for (uint64_t bytes = 256 * MIB; bytes >= 2 * MIB && fills < 64; ) {
        const struct gpud_guest_run run = {512 * MIB, bytes};
        if (gpud_guest_map_create(&run, 1, false, &fill[fills])) bytes /= 2;
        else fills++;
    }
    assert(fills < 64);
    assert(gpud_guest_promise(0, want) == 0 && !ps5wl_gpu_map_room(1));
    uint64_t room = want;
    while (gpud_guest_test_room = room, gpud_guest_promise(0, want) == 0) room += 64 << 10;
    uint64_t held = want;
    const struct gpud_guest_run other = {600 * MIB, 4 * MIB};
    assert(gpud_guest_map_create(&other, 1, true, &m) == ENOMEM && !ps5wl_gpu_map_room(1));
    assert(gpud_guest_promise(held, held + MIB) == held);                    /* no room for more */
    for (unsigned i = 0; i < N; i++) {
        const struct gpud_guest_run run = {maps[i].addr, maps[i].length};
        const uint64_t mapped = gpud_guest_mapped_bytes();
        assert(gpud_guest_map_create_promised(&run, 1, held, &made[i]) == 0 && gpud_guest_mapped_bytes() == mapped + maps[i].length);
        held = gpud_guest_promise(held, held - maps[i].length);
    }
    assert(held == 0 && ps5wl_gpu_map_room(room) && gpud_guest_map_create(&other, 1, true, &m) == 0);
    gpud_guest_test_room = UINT64_MAX;
    assert(gpud_guest_map_drop(m) == 0);
    for (unsigned i = 0; i < N; i++) assert(gpud_guest_map_drop(made[i]) == 0);
    while (fills) assert(gpud_guest_map_drop(fill[--fills]) == 0);
}

/* munmap does not wait for the GPU: every GPU import of a mapping holds it until the GPU's queue passed the free (RADV's retired call),
 * and a lost queue (no call) keeps it mapped for good. */
static void test_gpu_imports(void)
{
    const struct gpud_guest_run run = {330 * MIB, 4 * MIB};
    struct gpud_guest_map *map;
    assert(gpud_guest_map_create(&run, 1, true, &map) == 0);
    gpud_guest_map_observe(map);
    uint8_t *va = gpud_guest_map_va(map);
    ps5wl_host_pointer_imported(va, 4 * MIB);
    ps5wl_host_pointer_imported(va + MIB, MIB);
    ps5wl_host_pointer_imported(va + MIB, MIB);                           /* the same range again: one more BO */
    ps5wl_host_pointer_imported((void *)0x1000, 4096);                    /* not a guest mapping: ignored */
    assert(gpud_guest_map_drop(map) == 0 && gpud_guest_map_state(map) == GPUD_GUEST_MAPPED);   /* gpud let go, the GPU did not */
    ps5wl_host_pointer_retired(va, 4 * MIB);
    ps5wl_host_pointer_retired(va + MIB, MIB);
    ps5wl_host_pointer_retired((void *)0x1000, 4096);
    assert(gpud_guest_map_state(map) == GPUD_GUEST_MAPPED);
    ps5wl_host_pointer_retired(va + MIB, MIB);
    assert(gpud_guest_map_state(map) == GPUD_GUEST_UNMAPPED);
    gpud_guest_map_unobserve(map);

    /* a lost queue: no retired call, the pages stay mapped */
    const struct gpud_guest_run lost_run = {340 * MIB, 64 << 10};
    struct gpud_guest_map *lost;
    assert(gpud_guest_map_create(&lost_run, 1, true, &lost) == 0);
    gpud_guest_map_observe(lost);
    ps5wl_host_pointer_imported(gpud_guest_map_va(lost), 64 << 10);
    assert(gpud_guest_map_drop(lost) == 0 && gpud_guest_map_state(lost) == GPUD_GUEST_MAPPED);
    gpud_guest_map_unobserve(lost);
}

/* pool chunk `id`: 2 MiB of guest memory from 512 MiB + id * 2 MiB, given as 4 runs in reverse order */
#define CHUNK GPUD_GUEST_CHUNK
#define SPARE_ALL 96u   /* what the arena keeps empty when the guest has memory: 192 MiB */
/* The driver's side of a move: it calls back while its GPU stands still, or says that it did not come to rest. */
static int still, still_calls;
static uint8_t *still_va;
static int gpu_still(const struct ps5wl_moved *moved, uint32_t count, uint64_t timeout_ns, int (*move)(void *data, int back), void *data)
{
    still_calls++;
    assert(count && timeout_ns);
    if (still == EAGAIN) return EAGAIN;
    int rc = move(data, 0);
    if (!rc && still == ENOMEM) rc = move(data, 1) ? EIO : ENOMEM;   /* an address of its own could not follow */
    for (uint32_t i = 0; i < count; i++) assert((const uint8_t *)moved[i].va >= still_va && moved[i].bytes);
    return rc;
}

/* Two games' maps, one of them the end of a run of 8 MiB and scattered 4 KiB frames, the other a whole 2 MiB block: their pages in the first 32 MiB, which a screen image needs,
 * move.  What was in them is at the same addresses, the old pages are the guest's, the new ones are not. */
static void test_move(void)
{
    const uint64_t place = 512 * MIB, other = 600 * MIB;
    const struct gpud_guest_run first[] = {{place + 26 * MIB, 8 * MIB}, {other, 2 * MIB}, {place + 4 * MIB + 4096, 4096}, {place + 4 * MIB, 4096}}, second = {place, 2 * MIB};
    struct gpud_guest_map *a, *b;
    const uint64_t before = gpud_guest_mapped_bytes();
    assert(!gpud_guest_map_create(first, 4, true, &a) && !gpud_guest_map_create(&second, 1, true, &b));
    uint32_t *const va = gpud_guest_map_va(a), *const vb = gpud_guest_map_va(b);
    const uint32_t words = (uint32_t)(gpud_guest_map_bytes(a) / 4);
    for (uint32_t i = 0; i < words; i += 256) va[i] = i ^ 0xabcdef;
    for (uint32_t i = 0; i < 2 * MIB / 4; i += 256) vb[i] = i ^ 0x123456;
    still_va = (uint8_t *)(va < vb ? va : vb);
    gpud_guest_set_memory_move(gpu_still);
    /* out of [place, place + 32 MiB): 6 MiB of a's first run, its two frames, b; to where runs end elsewhere */
    const struct gpud_guest_run move[] = {
        {place + 26 * MIB, 6 * MIB}, {place + 4 * MIB, 2 * 4096}, {place, 2 * MIB},
        {620 * MIB, 4096}, {630 * MIB, 3 * MIB}, {640 * MIB, 5 * MIB + 4096},
    };
    struct gpud_guest_run wrong[6];
    memcpy(wrong, move, sizeof(wrong));
    wrong[2].addr = place + 8 * MIB;                                  /* a page nobody has: nothing moves */
    assert(gpud_guest_move(wrong, 6) == EAGAIN && !still_calls);
    memcpy(wrong, move, sizeof(wrong));
    wrong[4].addr = other - 2 * MIB;                                  /* a page the GPU has already */
    assert(gpud_guest_move(wrong, 6) == EINVAL && gpud_guest_move(move, 5) == EINVAL && !still_calls);
    for (still = EAGAIN; still; still = still == EAGAIN ? ENOMEM : 0) {
        assert(gpud_guest_move(move, 6) == still);
        assert(guest_word(place + 26 * MIB) == (0 ^ 0xabcdef));
        va[1] = 77 + (uint32_t)still;
        assert(guest_word(place + 26 * MIB + 4) == 77 + (uint32_t)still);
    }
    assert(gpud_guest_move(move, 6) == 0 && still_calls == 3);
    for (uint32_t i = 0; i < words; i += 256) assert(va[i] == (i ^ 0xabcdef));
    for (uint32_t i = 0; i < 2 * MIB / 4; i += 256) assert(vb[i] == (i ^ 0x123456));
    va[2] = 0x1111;
    va[6 * MIB / 4] = 0x2222;                                         /* the rest of the run stays where it was */
    va[10 * MIB / 4] = 0x3333;                                        /* the frames */
    vb[0] = 0x4444;
    assert(guest_word(620 * MIB + 8) == 0x1111 && guest_word(place + 32 * MIB) == 0x2222);
    assert(guest_word(640 * MIB + 3 * MIB) == 0x3333 || guest_word(640 * MIB + 3 * MIB - 4096) == 0x3333);
    assert(guest_word(place) != 0x4444 && gpud_guest_mapped_bytes() == before + gpud_guest_map_bytes(a) + gpud_guest_map_bytes(b));
    /* the place is the guest's again, whole; the new pages are the GPU's */
    const struct gpud_guest_run image = {place, 32 * MIB}, taken = {630 * MIB + MIB, 4096};
    struct gpud_guest_map *screen, *none;
    assert(gpud_guest_map_create(&taken, 1, true, &none) == EINVAL);
    assert(gpud_guest_map_create(&image, 1, true, &screen) == 0);
    memset(gpud_guest_map_va(screen), 0xee, 32 * MIB);
    for (uint32_t i = 256; i < 6 * MIB / 4; i += 256) assert(va[i] == (i ^ 0xabcdef));
    /* and once more, with the maps cut as they are now; then everything goes */
    const struct gpud_guest_run again[] = {{630 * MIB, 3 * MIB}, {660 * MIB, 3 * MIB}};
    gpud_guest_set_memory_move(NULL);
    assert(gpud_guest_move(again, 2) == 0 && still_calls == 3);
    for (uint32_t i = 256; i < 6 * MIB / 4; i += 256) assert(va[i] == (i ^ 0xabcdef));
    assert(!gpud_guest_map_drop(screen) && !gpud_guest_map_drop(a) && !gpud_guest_map_drop(b) && gpud_guest_mapped_bytes() == before);
    assert(!gpud_guest_map_create(first, 4, true, &a) && !gpud_guest_map_create(again, 2, true, &b));   /* no page stayed claimed */
    assert(!gpud_guest_map_drop(a) && !gpud_guest_map_drop(b));
}

static int give(uint32_t id)
{
    struct gpud_guest_run runs[4];
    for (uint32_t r = 0; r < 4; r++) runs[r] = (struct gpud_guest_run){512 * MIB + id * CHUNK + (3 - r) * CHUNK / 4, CHUNK / 4};
    return gpud_guest_pool_give(id, runs, 4);
}
static int take(uint32_t id) { return gpud_guest_pool_take(&id, SPARE_ALL); }
/* The guest wants back what it can get and can spare `spare` chunks.  How many came. */
static unsigned take_back(uint32_t spare, bool *given)
{
    unsigned n = 0;
    for (;; n++) {
        uint32_t id = GPUD_GUEST_CHUNK_ANY;
        const int rc = gpud_guest_pool_take(&id, spare);
        if (rc) {
            assert(rc == EBUSY);
            return n;
        }
        assert(given[id]);
        given[id] = false;
    }
}
/* The guest follows the wanted number, with the ids it has free. */
static unsigned give_wanted(bool *given, unsigned ids)
{
    unsigned have = 0, n = 0;
    for (unsigned i = 0; i < ids; i++) have += given[i];
    for (unsigned i = 0; i < ids && have < gpud_guest_pool_wanted(); i++) {
        if (given[i]) continue;
        assert(give(i) == 0);
        given[i] = true;
        have++;
        n++;
    }
    return n;
}

static void *give_later(void *arg)
{
    const struct timespec nap = {0, 50 * 1000 * 1000};
    nanosleep(&nap, NULL);
    (void)give_wanted(arg, 384);
    return NULL;
}

/* the renderer's lock, as vtest.c lets it go for a wait */
static bool renderer_held;
static unsigned renderer_waits;
void *ps5wl_gpud_renderer_wait_begin(void);
void ps5wl_gpud_renderer_wait_end(void *token);
void *ps5wl_gpud_renderer_wait_begin(void)
{
    if (!renderer_held) return NULL;
    renderer_held = false;
    renderer_waits++;
    return &renderer_held;
}
void ps5wl_gpud_renderer_wait_end(void *token)
{
    assert(token == &renderer_held);
    renderer_held = true;
}

static void test_arena(void)
{
    static bool given[384];
    void *va;
    bool settled;
    const uint64_t others = gpud_guest_mapped_bytes();               /* the lost-queue mapping of test_gpu_imports */
    assert(gpud_guest_pool_wanted() == 128);
    assert(ps5wl_arena_alloc(64 << 10, 0, &va) == ENOMEM);           /* no chunk yet: fails at once on a shared thread */
    assert(gpud_guest_pool_wanted() == 128);
    assert(take(0) == EINVAL);
    /* any ids: the arena puts the chunks one after another */
    assert(give(7) == 0 && give(3) == 0 && give(9) == 0);
    assert(give(3) == EINVAL);
    void *a, *b;
    assert(ps5wl_arena_alloc(1, 0, &a) == 0);                        /* one 64 KiB granule, at the arena's base */
    assert(ps5wl_arena_alloc(5 * MIB, 0, &b) == 0);
    assert((uint8_t *)b == (uint8_t *)a + (64 << 10));
    ((uint8_t *)a)[3 * MIB] = 0x5a;                                  /* in the second chunk, id 3: its bytes 1 MiB on, in its second run */
    uint8_t byte;
    assert(pread(guest_fd, &byte, 1, (off_t)(512 * MIB + 3 * CHUNK + CHUNK / 4)) == 1 && byte == 0x5a);
    assert(take(3) == EBUSY && take(9) == EBUSY);                    /* b lies in them */
    ps5wl_arena_free(b, 5 * MIB);
    assert(take(3) == 0 && take(9) == 0 && take(7) == EBUSY);
    given[7] = true;
    assert(gpud_guest_pool_wait_wanted(128, 10, &settled) == 128 && !settled);
    assert(give_wanted(given, 384) == 127);
    assert(gpud_guest_pool_wait_wanted(128, 10, &settled) == 128 && settled);

    /* A game's driver takes 1,000 blocks of 256 KiB and gives nineteen of twenty back.  What no block uses goes back to a guest that is short, whatever
     * lies around it: 64 MiB chunks all kept a block (0 of 256 MiB came back). */
    static void *block[1000];
    unsigned chunks = 0;
    for (unsigned i = 0; i < 1000; i++) {
        while (ps5wl_arena_alloc(256 << 10, 0, &block[i])) assert(give_wanted(given, 384) > 0);
        memset(block[i], (int)i, 256 << 10);
        (void)give_wanted(given, 384);
    }
    assert(gpud_guest_mapped_bytes() - others >= 250 * MIB + 90 * CHUNK);
    for (unsigned i = 0; i < 1000; i++)
        if (i % 20) ps5wl_arena_free(block[i], 256 << 10);
    for (unsigned i = 0; i < 384; i++) chunks += given[i];
    const unsigned back = take_back(8, given);
    printf("gpud-guest: 1000 blocks, 50 left: %u of %u chunks of 2 MiB came back to a guest that is short\n", back, chunks);
    fflush(stdout);
    assert(gpud_guest_mapped_bytes() - others <= (50 + 1 + 8) * CHUNK);
    assert(gpud_guest_pool_wanted() <= 50 + 1 + 8 && give_wanted(given, 384) == 0);      /* and the arena does not ask for them again */
    for (unsigned i = 0; i < 1000; i += 20)
        for (unsigned k = 0; k < 256 << 10; k += 4093) assert(((uint8_t *)block[i])[k] == (uint8_t)i);
    /* memory is there again: so are the empty chunks */
    assert(take_back(SPARE_ALL, given) == 0);
    assert(give_wanted(given, 384) >= 80);

    /* a request larger than any free run asks for the chunks it needs beside those that are there, at once, and fails on a shared thread */
    assert(ps5wl_arena_alloc(300 * MIB, 0, &b) == ENOMEM);
    const unsigned more = give_wanted(given, 384);
    assert(more > 0 && more <= 150);
    assert(ps5wl_arena_alloc(300 * MIB, 0, &b) == 0);
    ps5wl_arena_free(b, 300 * MIB);
    (void)take_back(SPARE_ALL, given);
    /* on a client's own thread it waits, bounded, for the chunks it asked for */
    pthread_t giver;
    assert(!pthread_create(&giver, NULL, give_later, given));
    gpud_guest_arena_wait_scope(true);
    assert(ps5wl_arena_alloc(300 * MIB, 0, &b) == 0);
    gpud_guest_arena_wait_scope(false);
    pthread_join(giver, NULL);
    ps5wl_arena_free(b, 300 * MIB);
    (void)take_back(SPARE_ALL, given);
    /* an OpenGL client's, under the renderer's lock: lets it go, waits, and has it again */
    renderer_held = true;
    assert(!pthread_create(&giver, NULL, give_later, given));
    assert(ps5wl_arena_alloc(300 * MIB, 0, &b) == 0 && renderer_held && renderer_waits == 1);
    pthread_join(giver, NULL);
    renderer_held = false;
    ps5wl_arena_free(b, 300 * MIB);
    for (unsigned i = 0; i < 1000; i += 20) ps5wl_arena_free(block[i], 256 << 10);
    ps5wl_arena_free(a, 1);
    (void)take_back(SPARE_ALL, given);
    assert(gpud_guest_pool_wanted() <= 128 + 16);
    (void)take_back(0, given);
    for (unsigned i = 0; i < 384; i++) assert(!given[i]);
    assert(take_back(SPARE_ALL, given) == 0);
    assert(gpud_guest_pool_wanted() == 128 && gpud_guest_mapped_bytes() == others);
}

/* A Venus device's own host memory: small blocks from the heap, large ones from the arena only (never the heap), aligned, reallocated
 * across the threshold with their bytes, and given back. */
static void test_host_memory(void)
{
    void *small = gpud_guest_host_alloc(100, 64);
    assert(small && !((uintptr_t)small & 63));
    assert(!gpud_guest_host_alloc(1 * MIB, 16));                     /* no pool chunk: a large block fails, no heap fallback */
    for (uint32_t i = 0; i < 4; i++) assert(give(i) == 0);
    void *large = gpud_guest_host_alloc(1 * MIB, 256);
    assert(large && !((uintptr_t)large & 255));
    memset(large, 0x3c, 1 * MIB);
    assert(take(0) == EBUSY);                                          /* it lies in the first pool chunk (first fit) */
    memset(small, 0x11, 100);
    void *grown = gpud_guest_host_realloc(small, 200 * 1024, 64);     /* heap -> arena, bytes kept */
    assert(grown && ((uint8_t *)grown)[0] == 0x11 && ((uint8_t *)grown)[99] == 0x11);
    void *shrunk = gpud_guest_host_realloc(grown, 50, 16);            /* arena -> heap */
    assert(shrunk && ((uint8_t *)shrunk)[49] == 0x11);
    assert(gpud_guest_host_realloc(shrunk, 0, 16) == NULL);           /* size 0 frees */
    gpud_guest_host_free(large);
    for (uint32_t i = 4; i-- > 0; ) assert(take(i) == 0);               /* every block went back */
    assert(gpud_guest_mapped_bytes() == 64 << 10);                    /* only the lost-queue mapping of test_gpu_imports */
}

static void test_limits(void)
{
    uint64_t heap = 1, vram = 1;
    assert(!gpud_guest_limits(&heap, &vram));
    gpud_guest_set_limits(0, 1408 * MIB);                            /* a heap of 0 is a limit, not "unset" */
    assert(gpud_guest_limits(&heap, &vram) && heap == 0 && vram == 1408 * MIB);
}

static void test_handover(void)
{
    void *va;
    uint64_t bytes, alignment;
    assert(!ps5wl_storage_take(&va, &bytes) && !ps5wl_storage_probe(1, 1));
    gpud_guest_storage_begin((void *)0x10000, 3 * GPUD_GUEST_PAGE);
    assert(ps5wl_storage_take(&va, &bytes) == 1 && va == (void *)0x10000 && bytes == 3 * GPUD_GUEST_PAGE);
    assert(!ps5wl_storage_take(&va, &bytes));                        /* one-shot */
    assert(gpud_guest_storage_end() && !gpud_guest_storage_end());
    gpud_guest_probe_begin();
    assert(ps5wl_storage_probe(1234567, 4096) == 1 && !ps5wl_storage_probe(1, 1));
    assert(gpud_guest_probe_end(&bytes, &alignment) && bytes == 1234567 && alignment == 4096);
    gpud_guest_probe_begin();
    assert(!gpud_guest_probe_end(&bytes, &alignment) && !bytes);
    assert(!ps5wl_arena_device());
    gpud_guest_device_scope(true);
    assert(ps5wl_arena_device());
    gpud_guest_device_scope(false);
}

int main(void)
{
    char path[] = "gpud-guest-memXXXXXX";
    guest_fd = mkstemp(path);
    assert(guest_fd >= 0 && !ftruncate(guest_fd, (off_t)GUEST_BYTES));
    setenv(GPUD_GUEST_MEM_ENV, path, 1);
    assert(gpud_guest_backend_ready());   /* the backend has the file open */
    unlink(path);
    test_runs();
    test_maps();
    test_many_runs();
    test_alignment();
    test_stray_reads();
    test_claims();
    test_promise();
    test_gpu_imports();
    test_move();
    test_arena();
    test_host_memory();
    test_handover();
    test_limits();
    puts("gpud-guest ok");
    return 0;
}
