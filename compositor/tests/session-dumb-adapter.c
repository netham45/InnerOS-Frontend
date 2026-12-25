/* The PS5 compositor's guest-page mapping backend (session_ps5_dumb.c, gpud's ps5wl_gpud_guest_ops) against a fake SDK.
 * "Direct memory" is a memfd; MapDirectMemory is a fixed shared mapping of it.
 * A mapped range must be the donated pages themselves (no copy), back to back across
 * runs and extent boundaries, refuse what is outside the guest's RAM, and an unmap that
 * keeps the range puts the spare block (or, without one, a reservation) straight over the views (no unmap first: no hole another mapping could take).
 *   cc -std=gnu11 -Wall -Wextra -DPS5WL_PS5 -DPS5WL_SESSION=1 -I<wlroots include> -I gpu-server/include -I compositor/src \
 *      -I <lkl-freebsd>/ps5/app -I <lkl-freebsd>/core/include compositor/tests/session-dumb-adapter.c compositor/src/session_ps5_dumb.c */
#define _GNU_SOURCE
#define PS5WL_PS5 1
#define PS5WL_SESSION 1
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wlr/util/log.h>

#include "ps5wl_gpud.h"
#include "ps5wl_donate.h"
#include "lkl_core_abi.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "dumb adapter failed at line %d: %s\n", __LINE__, #c); return 1; } } while (0)

#define MIB ((size_t)1 << 20)
static int dmem_fd, map_calls, fail_map_at, fail_unmap, fail_reserve_fixed, enable_calls, munmap_calls, room_calls, no_room, no_high, spares;
static uint64_t tables;     /* what the last map asked the page-table pool for */
#define LOW_END ((uintptr_t)0x800000000)          /* the system's default window ends here; above it a range needs an address */
#define RADV_END ((uintptr_t)0x8000000000)        /* the PRT aperture and RADV's device-memory region lie below this */
#define LOW_HOLE ((size_t)12 << 30)               /* the largest hole of the default window on the console */
static struct ps5wl_gpud_guest_ops ops;

void _wlr_log(enum wlr_log_importance importance, const char *fmt, ...) { (void)importance; (void)fmt; }
int ps5wl_gpud_guest_enable(const struct ps5wl_gpud_guest_ops *o, void *opaque)
{
    (void)opaque;
    if (!o || !o->reserve || !o->map || !o->unmap || !o->room) return -EINVAL;
    ops = *o;
    enable_calls++;
    return 0;
}
/* The core: whether Sony's page tables have room for a mapping of `donated` bytes. */
int ps5wl_core_ctl(unsigned op, void *args)
{
    struct lkl_ctl_ram_args *a = args;
    if (op != LKL_CTL_RAM || a->cmd != LKL_RAM_MAP_ROOM || (a->donated % (2 * MIB) && a->donated != MIB)) return -ENOSYS;
    room_calls++;
    tables = a->donated / (2 * MIB);
    a->taken = no_room ? 0 : 1;
    return 0;
}
int32_t sceKernelReserveVirtualRange(void **address, size_t length, int flags, size_t alignment)
{
    if (flags == 0x10) {   /* over the caller's own range, at exactly that address */
        if (fail_reserve_fixed) return -1;
        return mmap(*address, length, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == *address ? 0 : -1;
    }
    if (flags) return -1;
    if (*address ? no_high || (uintptr_t)*address < LOW_END : length > LOW_HOLE) return -1;
    size_t over = length + alignment;
    char *p = mmap(*address, over, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return -1;
    char *a = (char *)(((uintptr_t)p + alignment - 1) & ~(uintptr_t)(alignment - 1));
    if (a > p) munmap(p, (size_t)(a - p));
    if (p + over > a + length) munmap(a + length, (size_t)(p + over - (a + length)));
    *address = a;
    return 0;
}
#define SPARE_AT ((int64_t)60 * (int64_t)MIB)      /* the spare block's direct memory */
int64_t sceKernelGetDirectMemorySize(void) { return (int64_t)(64 * MIB); }
int32_t sceKernelAllocateDirectMemory(int64_t start, int64_t end, size_t length, size_t alignment, int type, int64_t *physical)
{
    if (start || end != (int64_t)(64 * MIB) || length != 2 * MIB || alignment != 2 * MIB || type != 12 || spares++) return -1;
    *physical = SPARE_AT;
    return 0;
}
int32_t sceKernelReleaseDirectMemory(int64_t start, size_t length) { (void)start; (void)length; return -1; }
int32_t sceKernelMapDirectMemory(void **address, size_t length, int prot, int flags, int64_t offset, size_t alignment)
{
    if (!flags && !*address && offset == SPARE_AT && prot == 0x33) {   /* the first view of the spare block, wherever there is room */
        *address = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, dmem_fd, (off_t)offset);
        return *address == MAP_FAILED ? -1 : 0;
    }
    if (prot != 0x33 || flags != 0x10 || alignment != 0x4000 || (offset & 0x3fff)) return -1;
    if (++map_calls == fail_map_at) return -1;
    void *p = mmap(*address, length, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, dmem_fd, (off_t)offset);
    return p == MAP_FAILED ? -1 : 0;
}
int32_t sceKernelMunmap(void *address, size_t length)
{
    munmap_calls++;
    if (fail_unmap) { fail_unmap--; return -1; }
    return munmap(address, length);
}

int ps5wl_session_dumb_begin(const struct ps5wl_donation *d, uint64_t guest_ram_bytes);

static unsigned live_maps(void)
{
    FILE *f = fopen("/proc/self/maps", "r");
    char line[512];
    unsigned n = 0;
    while (f && fgets(line, sizeof(line), f)) if (strstr(line, "dmem")) n++;
    if (f) fclose(f);
    return n;
}

int main(void)
{
    dmem_fd = memfd_create("dmem", 0);
    CHECK(dmem_fd >= 0 && !ftruncate(dmem_fd, 64 * MIB) && pwrite(dmem_fd, "stale", 5, SPARE_AT + 0x100000) == 5);
    struct ps5wl_donation d;
    memset(&d, 0, sizeof(d));
    d.n = 2;
    d.ext[0].len = 4 * MIB; d.ext[0].phys = 1 * MIB;      /* guest bytes [0, 4M) */
    d.ext[1].len = 4 * MIB; d.ext[1].phys = 16 * MIB;     /* guest bytes [4M, 8M): NOT adjacent physically */
    CHECK(ps5wl_session_dumb_begin(&d, 8 * MIB) == 0 && ops.map && enable_calls == 1);
    CHECK(ps5wl_session_dumb_begin(&d, 9 * MIB) == -EINVAL);   /* RAM longer than the donation */
    CHECK(ps5wl_session_dumb_begin(&d, 8 * MIB) == 0);
    CHECK(enable_calls == 1 && spares == 1);                       /* a later session refreshes the extents only */

    /* Fill "direct memory" with a position-dependent pattern. */
    uint8_t *pm = mmap(NULL, 64 * MIB, PROT_READ | PROT_WRITE, MAP_SHARED, dmem_fd, 0);
    CHECK(pm != MAP_FAILED);
    for (size_t i = 0; i < (size_t)SPARE_AT; i += 4096) memset(pm + i, (int)((i >> 12) & 0xff) ^ 0x5a, 4096);
    const unsigned before = live_maps();
    /* Runs placed back to back: one inside extent 0, one crossing the extent boundary, one in extent 1. */
    const uint64_t total = 0x100000 + 0x10000 + 0x4000;
    void *base = NULL;
    CHECK(ops.reserve(NULL, total, 0x4000, &base) == 0 && base && !((uintptr_t)base & 0x3fff));
    uint8_t *w = base;
    CHECK(ops.map(NULL, w, 0x40000, 0x100000) == 0);
    CHECK(ops.map(NULL, w + 0x100000, 0x3f8000, 0x10000) == 0);    /* crosses guest offset 4 MiB */
    CHECK(ops.map(NULL, w + 0x110000, 0x600000, 0x4000) == 0);
    CHECK(!memcmp(w, pm + 1 * MIB + 0x40000, 0x100000));
    CHECK(!memcmp(w + 0x100000, pm + 1 * MIB + 0x3f8000, 0x8000));                 /* ext0's last 32 KiB */
    CHECK(!memcmp(w + 0x100000 + 0x8000, pm + 16 * MIB, 0x8000));                   /* ext1's first 32 KiB, NOT adjacent physically */
    CHECK(!memcmp(w + 0x110000, pm + 16 * MIB + 0x200000, 0x4000));                 /* guest 0x600000 -> ext1 + 2 MiB */
    /* No copy: a write through the range is the donated page. */
    w[0x100000 + 0x8000 + 5] = 0xc7;
    CHECK(pm[16 * MIB + 5] == 0xc7);

    /* Unmap keeping the range: the spare block answers at every address of it, zeroed when the session began, and new views replace it. */
    static const uint8_t zero[0x4000];
    munmap_calls = 0;
    CHECK(ops.unmap(NULL, w, total, true) == 0 && live_maps() > before && munmap_calls == 0);    /* replaced, never unmapped first */
    for (size_t i = 0; i < total; i += sizeof(zero)) CHECK(!memcmp(w + i, zero, sizeof(zero)));
    const uint64_t in = (uintptr_t)w & (2 * MIB - 1);                    /* each address its own offset in the block: whole 2 MiB are one leaf */
    w[5] = 0x7e;
    CHECK(pm[SPARE_AT + (int64_t)in + 5] == 0x7e && pm[16 * MIB + 5] == 0xc7);                    /* a stale write leaves the guest's page alone */
    CHECK(ops.map(NULL, w, 0x600000, 0x4000) == 0 && !memcmp(w, pm + 16 * MIB + 0x200000, 0x4000));
    CHECK(ops.unmap(NULL, w, total, false) == 0 && live_maps() == before);
    /* The spare block over a range of several 2 MiB blocks that starts inside one. */
    CHECK(ops.reserve(NULL, 8 * MIB, 2 * MIB, &base) == 0);
    w = base;
    CHECK(ops.unmap(NULL, w + 0x10000, 6 * MIB, true) == 0);
    w[2 * MIB + 9] = 0x31;
    CHECK(w[4 * MIB + 9] == 0x31 && w[6 * MIB + 9] == 0x31 && pm[SPARE_AT + 9] == 0x31);
    CHECK(ops.unmap(NULL, w, 8 * MIB, false) == 0 && live_maps() == before);

    /* Refusals: nothing is mapped. */
    CHECK(ops.reserve(NULL, total, 0x4000, &base) == 0);
    w = base;
    CHECK(ops.map(NULL, w, 0x100, 0x4000) == -EINVAL);                     /* not a 16 KiB group */
    CHECK(ops.map(NULL, w, 8 * MIB - 0x4000, 0x8000) == -EINVAL);          /* beyond the guest's RAM */
    CHECK(ops.map(NULL, w + 0x100, 0, 0x4000) == -EINVAL);                 /* unaligned address */
    CHECK(ops.reserve(NULL, 0x100, 0x4000, &base) == -EINVAL);
    CHECK(ops.reserve(NULL, total, 0x3000, &base) == -EINVAL && ops.reserve(NULL, total, 0x2000, &base) == -EINVAL);
    CHECK(live_maps() == before);
    /* A refused SDK view is an error; the caller unmaps what it placed. */
    map_calls = 0; fail_map_at = 2;
    CHECK(ops.map(NULL, w + 0x100000, 0x3f8000, 0x10000) == -ENOMEM);     /* the extent-1 half fails */
    CHECK(live_maps() == before + 1);
    fail_map_at = 0;
    /* A failed unmap keeps the views (the pages may still be referenced); the retry removes them. */
    fail_unmap = 1;
    CHECK(ops.unmap(NULL, w, total, false) == -EIO && live_maps() == before + 1);
    CHECK(ops.unmap(NULL, w, total, false) == 0 && live_maps() == before);
    /* The spare block refused: a reservation serves; that refused too: reported. */
    CHECK(ops.reserve(NULL, total, 0x4000, &base) == 0 && ops.map(NULL, base, 0x40000, 0x4000) == 0);
    fail_map_at = map_calls + 1;
    CHECK(ops.unmap(NULL, base, total, true) == 0 && live_maps() == before);
    fail_reserve_fixed = 1;
    fail_map_at = map_calls + 1;
    CHECK(ops.unmap(NULL, base, total, true) == -EIO);
    fail_map_at = 0;
    /* No room in the system's page tables: room says so and a map is refused before any view is made. */
    CHECK(ops.room(NULL, MIB) == 1 && room_calls >= 1);
    no_room = 1;
    CHECK(ops.reserve(NULL, total, 0x4000, &base) == 0);
    const unsigned views = live_maps();
    CHECK(ops.room(NULL, MIB) == 0 && ops.map(NULL, base, 0x40000, 0x4000) == -ENOMEM && live_maps() == views);
    no_room = 0;
    CHECK(ops.map(NULL, base, 0x40000, 0x4000) == 0 && ops.unmap(NULL, base, total, false) == 0);
    /* An aligned reservation: 2 MiB ranges line up with the donated 2 MiB blocks. */
    void *wide = NULL;
    CHECK(ops.reserve(NULL, 4 * MIB, 2 * MIB, &wide) == 0 && !((uintptr_t)wide & (2 * MIB - 1)));
    /* What a map asks of the page-table pool: nothing for whole 2 MiB blocks of memory at 2 MiB of addresses, one table for each block besides. */
    CHECK(ops.map(NULL, wide, 4 * MIB, 4 * MIB) == 0 && tables == 0);                       /* extent 1 is 2 MiB aligned */
    CHECK(ops.map(NULL, (uint8_t *)wide + 0x10000, 4 * MIB + 0x10000, 3 * MIB) == 0 && tables == 2);   /* lined up, two partial ends */
    CHECK(ops.map(NULL, (uint8_t *)wide + 0x10000, 4 * MIB + 0x10000, 0x4000) == 0 && tables == 1);
    CHECK(ops.map(NULL, wide, 0, 4 * MIB) == 0 && tables == 2);                             /* extent 0 lies 1 MiB off: a table for every block */
    CHECK(ops.map(NULL, wide, 2 * MIB, 4 * MIB) == 0 && tables == 1);                       /* across both: only the half in extent 0 */
    /* gpud's arena finds a range although the default window has no hole for it, outside what RADV places itself. */
    void *arena = NULL;
    CHECK(ops.reserve(NULL, (uint64_t)16 << 30, 64 * MIB, &arena) == 0 && (uintptr_t)arena >= RADV_END && !((uintptr_t)arena & (64 * MIB - 1)));
    CHECK(ops.unmap(NULL, arena, (uint64_t)16 << 30, false) == 0);
    /* No range above: one in the default window serves as long as it fits there. */
    no_high = 1;
    CHECK(ops.reserve(NULL, (uint64_t)8 << 30, 64 * MIB, &arena) == 0 && ops.unmap(NULL, arena, (uint64_t)8 << 30, false) == 0);
    CHECK(ops.reserve(NULL, (uint64_t)16 << 30, 64 * MIB, &arena) == -ENOMEM);
    no_high = 0;
    puts("PS5 guest-page mapping backend: back-to-back SDK views across extents, no copy, the spare block behind freed ranges, refusals PASS");
    return 0;
}
