/* Host test of compositor/src/mmap_census.c: a synthetic allocator pattern; the census must match it exactly (by size class, by caller), follow partial munmaps,
 * and the cover query must see exactly the live ranges.
 * cc -std=gnu11 -Wall -Wextra -Werror -Icommon/ps5log -Icompositor/src -Wl,--wrap=mmap,--wrap=munmap -o build/mmap-census gpu-server/tests/mmap-census.c compositor/src/mmap_census.c -ldl -pthread */
#include "mmap_census.h"

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static char captured[16384];
void ps5log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    size_t n = strlen(captured);
    vsnprintf(captured + n, sizeof(captured) - n, fmt, ap);
    va_end(ap);
    strncat(captured, "\n", sizeof(captured) - strlen(captured) - 1);
}

#define PAGE 16384u
static void *anon(size_t len) { void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0); assert(p != MAP_FAILED); return p; }
__attribute__((noinline)) static void *via_a(size_t len) { void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0); __asm__ volatile("" ::: "memory"); return p; }
__attribute__((noinline)) static void *via_b(size_t len) { void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0); __asm__ volatile("" ::: "memory"); return p; }

int main(void)
{
    /* 100 mappings of 144 KiB from one caller, 40 of 2 MiB from another, 10 of 8 KiB, one file mapping (not counted) */
    void *a[100], *b[40], *c[10];
    for (int i = 0; i < 100; i++) a[i] = anon(144u << 10);
    for (int i = 0; i < 40; i++) b[i] = anon(2u << 20);
    const size_t pg = (size_t)sysconf(_SC_PAGESIZE);
    for (int i = 0; i < 10; i++) c[i] = anon(4 * pg);
    void *f = mmap(NULL, PAGE, PROT_READ, MAP_PRIVATE, 0 /* stdin is fine for a non-anonymous mapping request */, 0);
    if (f != MAP_FAILED) munmap(f, PAGE);

    ps5wl_mmap_census_begin();
    captured[0] = '\0';
    ps5wl_mmap_census_log();
    assert(strstr(captured, "live=150 "));
    /* 100*144K = 14400K = 14 MiB (rounded down) + 40*2M = 80 MiB + 10*8K */
    assert(strstr(captured, "<=256K:100/14MiB") && strstr(captured, "=2M:40/80MiB") && strstr(captured, "<=16K:10/0MiB"));
    assert(strstr(captured, "bytes=94MiB"));
    assert(ps5wl_mmap_census_cover((uint64_t)(uintptr_t)a[7], (uint64_t)(uintptr_t)a[7] + 1));
    assert(ps5wl_mmap_census_cover((uint64_t)(uintptr_t)b[3] + (1u << 20), (uint64_t)(uintptr_t)b[3] + (1u << 20) + 8));
    assert(!ps5wl_mmap_census_cover(0x1000, 0x2000));

    /* free half of a, all of b: exact; trim the tail and the head of one c mapping: the rest stays recorded */
    for (int i = 0; i < 100; i += 2) assert(munmap(a[i], 144u << 10) == 0);
    for (int i = 0; i < 40; i++) assert(munmap(b[i], 2u << 20) == 0);
    assert(munmap((char *)c[0] + 3 * pg, pg) == 0);   /* tail cut: the head stays recorded */
    assert(munmap(c[1], pg) == 0);                      /* head cut: the rest stays recorded at the new start */
    ps5wl_mmap_census_begin();
    captured[0] = '\0';
    ps5wl_mmap_census_log();
    assert(strstr(captured, "live=60 ") && strstr(captured, "<=256K:50/7MiB") && strstr(captured, "=2M:0/0MiB"));
    assert(!ps5wl_mmap_census_cover((uint64_t)(uintptr_t)a[0], (uint64_t)(uintptr_t)a[0] + 1));
    assert(ps5wl_mmap_census_cover((uint64_t)(uintptr_t)a[1], (uint64_t)(uintptr_t)a[1] + 1));

    /* callers: two different call sites are two distinct callers with their own counts */
    void *x[30], *y[12];
    for (int i = 0; i < 30; i++) x[i] = via_a(65u << 10);
    for (int i = 0; i < 12; i++) y[i] = via_b(300u << 10);
    ps5wl_mmap_census_begin();
    captured[0] = '\0';
    ps5wl_mmap_census_log();
    assert(strstr(captured, "caller #1") && strstr(captured, "live=12 bytes=3600KiB"));   /* 12 * 300 KiB is the biggest */
    assert(strstr(captured, "live=30 bytes=1950KiB"));
    for (int i = 0; i < 30; i++) munmap(x[i], 65u << 10);
    for (int i = 0; i < 12; i++) munmap(y[i], 300u << 10);
    for (int i = 1; i < 100; i += 2) munmap(a[i], 144u << 10);
    munmap((char *)c[0], 3 * pg); munmap((char *)c[1] + pg, 3 * pg);
    for (int i = 2; i < 10; i++) munmap(c[i], 4 * pg);
    ps5wl_mmap_census_begin();
    captured[0] = '\0';
    ps5wl_mmap_census_log();
    assert(strstr(captured, "live=0 "));
    puts("PASS");
    return 0;
}
