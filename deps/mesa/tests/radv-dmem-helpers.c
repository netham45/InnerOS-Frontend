/* Host test for the direct-memory helpers of deps/mesa/patches/0020 (RADV's BO memory comes from gpud's balloon arena first, the SDK
 * otherwise).  radv-dmem-helpers.py compiles the helper block extracted from the patch with the fakes below. */
#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <threads.h>

#define RADV_PS5_DIRECT_TYPE 12
static int64_t sce_size(void) { return 1ll << 34; }
#define sceKernelGetDirectMemorySize sce_size
static unsigned sdk_allocs, sdk_releases;
static int sdk_alloc_rc;
static int32_t sceKernelAllocateDirectMemory(int64_t b, int64_t e, uint64_t n, uint64_t a, int t, int64_t *out)
{ (void)b; (void)e; (void)n; (void)a; (void)t; sdk_allocs++; if (sdk_alloc_rc) return sdk_alloc_rc; *out = 0x500000000ll; return 0; }
static int32_t sceKernelReleaseDirectMemory(int64_t p, uint64_t n) { (void)p; (void)n; sdk_releases++; return 0; }

/* what gpud exports: found by dlsym(RTLD_DEFAULT) because the test executable is linked -rdynamic */
static unsigned arena_allocs, arena_frees;
static int arena_alloc_rc, arena_free_rc;
int ps5wl_radv_dmem_alloc(uint64_t bytes, uint64_t alignment, uint64_t *dmem)
{ (void)bytes; (void)alignment; arena_allocs++; if (arena_alloc_rc) return arena_alloc_rc; *dmem = 0x140000000ull; return 0; }
int ps5wl_radv_dmem_free(uint64_t dmem, uint64_t bytes)
{ (void)bytes; arena_frees++; return dmem >= 0x100000000ull && dmem < 0x300000000ull ? arena_free_rc : -ENOENT; }

#include "helpers.inc"

int main(void)
{
    int64_t p = 0;
    /* arena first */
    assert(radv_ps5_direct_alloc(1 << 20, 1 << 21, &p) == 0 && p == 0x140000000ll && arena_allocs == 1 && sdk_allocs == 0);
    radv_ps5_direct_release(p, 1 << 20);
    assert(arena_frees == 1 && sdk_releases == 0);                 /* consumed by the arena: never released to the SDK */
    /* the arena refuses: the SDK serves */
    arena_alloc_rc = -ENOMEM;
    assert(radv_ps5_direct_alloc(1 << 20, 1 << 21, &p) == 0 && p == 0x500000000ll && arena_allocs == 2 && sdk_allocs == 1);
    arena_alloc_rc = 0;
    /* an SDK range is not the arena's: the arena says ENOENT, the SDK releases it */
    radv_ps5_direct_release(0x500000000ll, 1 << 20);
    assert(arena_frees == 2 && sdk_releases == 1);
    /* both refuse: the failure is the SDK's */
    arena_alloc_rc = -ENOMEM; sdk_alloc_rc = -1;
    assert(radv_ps5_direct_alloc(1 << 20, 1 << 21, &p) == -1);
    /* an arena range after HALT: the arena is dead but still consumes it (0), no SDK release */
    arena_alloc_rc = 0; sdk_alloc_rc = 0; sdk_releases = 0;
    radv_ps5_direct_release(0x1c0000000ll, 1 << 20);
    assert(sdk_releases == 0);
    puts("radv dmem helpers: PASS");
    return 0;
}
