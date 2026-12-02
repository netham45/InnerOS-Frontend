/* The PS5 compositor's dumb-scanout window adapter against a fake SDK.
 * "Direct memory" is a memfd; MapDirectMemory is a fixed shared mapping of it.
 * The window must be the donated pages themselves (no copy), contiguous across
 * runs and extent boundaries, and fail closed with nothing left mapped. */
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

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "dumb adapter failed at line %d: %s\n", __LINE__, #c); return 1; } } while (0)

static int dmem_fd, map_calls, fail_map_at, fail_unmap, mapped_views;
static struct ps5wl_gpud_dumb_ops ops;
static uint64_t enabled_bytes;

void _wlr_log(enum wlr_log_importance importance, const char *fmt, ...) { (void)importance; (void)fmt; }
int ps5wl_gpud_dumb_enable(const struct ps5wl_gpud_dumb_ops *o, void *opaque, uint64_t bytes)
{
    (void)opaque;
    if (!o || !o->map || !o->unmap) return -EINVAL;
    ops = *o;
    enabled_bytes = bytes;
    return 0;
}
int32_t sceKernelReserveVirtualRange(void **address, size_t length, int flags, size_t alignment)
{
    (void)flags;
    size_t over = length + alignment;
    char *p = mmap(NULL, over, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return -1;
    char *a = (char *)(((uintptr_t)p + alignment - 1) & ~(uintptr_t)(alignment - 1));
    if (a > p) munmap(p, (size_t)(a - p));
    if (p + over > a + length) munmap(a + length, (size_t)(p + over - (a + length)));
    *address = a;
    return 0;
}
int32_t sceKernelMapDirectMemory(void **address, size_t length, int prot, int flags, int64_t offset, size_t alignment)
{
    if (prot != 0x33 || flags != 0x10 || alignment != 0x4000 || (offset & 0x3fff)) return -1;
    if (++map_calls == fail_map_at) return -1;
    void *p = mmap(*address, length, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, dmem_fd, (off_t)offset);
    if (p == MAP_FAILED) return -1;
    mapped_views++;
    return 0;
}
int32_t sceKernelMunmap(void *address, size_t length)
{
    if (fail_unmap) { fail_unmap--; return -1; }
    mapped_views = 0;
    return munmap(address, length);
}

int ps5wl_session_dumb_begin(const struct ps5wl_donation *d, uint64_t guest_ram_bytes);

static unsigned live_maps(void *base)
{
    char key[32];
    snprintf(key, sizeof(key), "%lx-", (unsigned long)(uintptr_t)base);
    FILE *f = fopen("/proc/self/maps", "r");
    char line[512];
    unsigned n = 0;
    while (f && fgets(line, sizeof(line), f)) if (strstr(line, "dmem")) n++;
    if (f) fclose(f);
    return n;
}

int main(void)
{
    const size_t MIB = 1u << 20;
    dmem_fd = memfd_create("dmem", 0);
    CHECK(dmem_fd >= 0 && !ftruncate(dmem_fd, 64 * MIB));
    struct ps5wl_donation d;
    memset(&d, 0, sizeof(d));
    d.n = 2;
    d.ext[0].len = 4 * MIB; d.ext[0].phys = 1 * MIB;      /* guest bytes [0, 4M) */
    d.ext[1].len = 4 * MIB; d.ext[1].phys = 16 * MIB;     /* guest bytes [4M, 8M): NOT adjacent physically */
    CHECK(ps5wl_session_dumb_begin(&d, 8 * MIB) == 0 && enabled_bytes == 8 * MIB && ops.map);
    CHECK(ps5wl_session_dumb_begin(&d, 9 * MIB) == -EINVAL);   /* RAM longer than the donation */
    CHECK(ps5wl_session_dumb_begin(&d, 8 * MIB) == 0);

    /* Fill "direct memory" with a position-dependent pattern. */
    uint8_t *pm = mmap(NULL, 64 * MIB, PROT_READ | PROT_WRITE, MAP_SHARED, dmem_fd, 0);
    CHECK(pm != MAP_FAILED);
    for (size_t i = 0; i < 64 * MIB; i += 4096) memset(pm + i, (int)((i >> 12) & 0xff) ^ 0x5a, 4096);
    /* Runs: one inside extent 0, one crossing the extent boundary, one in extent 1. */
    struct ps5wl_gpud_rammap_run runs[] = {{0x40000, 0x100000}, {0x3f8000, 0x10000 + 0x8000}, {0x600000, 0x4000}};
    runs[1] = (struct ps5wl_gpud_rammap_run){0x3f8000, 0x10000};   /* crosses guest offset 4 MiB */
    void *base = NULL, *token = NULL;
    CHECK(ops.map(NULL, runs, 3, &base, &token) == 0 && base && token && !((uintptr_t)base & 0x3fff));
    uint8_t *w = base;
    /* run 0 -> ext0 phys 1M + 0x40000; run 1 starts 0x8000 below the boundary. */
    CHECK(!memcmp(w, pm + 1 * MIB + 0x40000, 0x100000));
    CHECK(!memcmp(w + 0x100000, pm + 1 * MIB + 0x3f8000, 0x8000));                 /* ext0's last 32 KiB */
    CHECK(!memcmp(w + 0x100000 + 0x8000, pm + 16 * MIB, 0x8000));                   /* ext1's first 32 KiB, NOT adjacent physically */
    CHECK(!memcmp(w + 0x110000, pm + 16 * MIB + 0x200000, 0x4000));                 /* guest 0x600000 -> ext1 + 2 MiB */
    /* No copy: a write through the window is the donated page. */
    w[0x100000 + 0x8000 + 5] = 0xc7;
    CHECK(pm[16 * MIB + 5] == 0xc7);
    CHECK(ops.unmap(NULL, token) == 0);

    /* Refusals leave nothing mapped. */
    struct ps5wl_gpud_rammap_run bad[] = {{0x100, 0x4000}};
    CHECK(ops.map(NULL, bad, 1, &base, &token) == -EINVAL);                         /* not a 16 KiB group */
    struct ps5wl_gpud_rammap_run beyond[] = {{8 * MIB - 0x4000, 0x8000}};
    CHECK(ops.map(NULL, beyond, 1, &base, &token) == -EINVAL);
    map_calls = 0; fail_map_at = 3;
    unsigned before = live_maps(NULL);
    CHECK(ops.map(NULL, runs, 3, &base, &token) == -EIO);                           /* third view fails: rolled back */
    CHECK(live_maps(NULL) == before);
    fail_map_at = 0;

    /* If rollback itself fails, only the returned token can release the
     * partially mapped reservation. It is not a usable scanout. */
    base = token = NULL;
    map_calls = 0; fail_map_at = 3; fail_unmap = 1;
    CHECK(ops.map(NULL, runs, 3, &base, &token) == -EIO);
    CHECK(base != NULL && token != NULL && live_maps(NULL) == before + 2);
    CHECK(ops.unmap(NULL, token) == 0 && live_maps(NULL) == before);
    fail_map_at = 0;

    /* A failed unmap retains the token for a later retry; the retry frees it. */
    CHECK(ops.map(NULL, runs, 3, &base, &token) == 0);
    fail_unmap = 1;
    CHECK(ops.unmap(NULL, token) == -EIO);
    CHECK(ops.unmap(NULL, token) == 0);
    puts("PS5 dumb-scanout window adapter: back-to-back SDK views across extents, no copy, fail-closed rollback PASS");
    return 0;
}
