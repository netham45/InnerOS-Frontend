/* radv-prt-isolation.c: one device's failed sparse bind must not take the PRT aperture, or the other devices, down (pf183); a buffer of guest RAM
 * (a host-pointer import: no pieces, no physical) binds by the direct memory behind its address (patch 0140); a freed buffer leaves no alias in the
 * aperture (ps5_prt_forget), however binds, rebinds and unbinds cut the ranges that held it.
 *
 * Compiles the REAL winsys/ps5/radv_ps5_prt.c with -D__PROSPERO__ against a mocked SDK (sceKernelMapDirectMemory & co: every call is recorded, a chosen
 * call fails) and a mocked radv_ps5_va_direct_extent (the GPU server's mapping of guest runs), with the per-device lost state (radv_ps5_device_lost_*, in
 * radv_ps5_prt.c) that radv_ps5_buffer_virtual_bind() and radv_ps5_cs_submit() consult. Two "devices" share the process's aperture and its one queue,
 * exactly as the compositor's Zink device and a Venus context do:
 *   - device A binds a buffer of guest RAM, one map per physically continuous run; the same bind failing halfway loses A only: its next bind and
 *     submit are refused;
 *   - device B, afterwards, binds a piece buffer and a physical buffer into the same aperture and both succeed; the aperture is still ready;
 *   - forgetting a buffer unmaps exactly the aperture ranges still bound to it, also after a rebind cut one of them in two, and nothing else.
 *
 * Build (from a patched Mesa tree MESA and a host build of it, BUILD, for Mesa's util library):
 *   gcc -std=gnu11 -O1 -g -Wall -D__PROSPERO__ -rdynamic -I MESA/src/amd/vulkan/winsys/ps5 -I MESA/src -I MESA/src/util -I MESA/src/amd/vulkan -I MESA/include \
 *       -I BUILD/src -I BUILD/src/util deps/mesa/tests/radv-prt-isolation.c MESA/src/amd/vulkan/winsys/ps5/radv_ps5_prt.c BUILD/src/util/libmesa_util.a \
 *       -lpthread -ldl -lm -o radv-prt-isolation */
#include "radv_ps5_platform.h"
#include "radv_ps5_direct_ranges.h"
#include "radv_ps5_metrics.h"
#include <stdio.h>
#include <string.h>

struct ps5m_sce_stat ps5m_sce[PS5M_SCE_COUNT];
void radv_ps5_cpu_flush(const void *address, size_t bytes) { (void)address; (void)bytes; }

#define PAGE RADV_PS5_PAGE_BYTES
#define MIB (UINT64_C(1) << 20)
static int failures, checks;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

/* ---- mocked SDK ---- */
static int map_calls, map_fail_at;                    /* map_fail_at: the N-th MapDirectMemory since the last reset fails (0 = never) */
static struct { uint64_t va, len; int64_t sdk; } maps[4096];
static int unmap_calls;
static struct { uint64_t va, len; } unmaps[64];
static int32_t aperture_calls;
int32_t sceKernelSetPrtAperture(uint32_t id, uint64_t start, uint64_t bytes) { (void)id; (void)start; (void)bytes; aperture_calls++; return 0; }
int32_t sceKernelReserveVirtualRange(void **address, size_t length, int flags, size_t alignment) { (void)length; (void)flags; (void)alignment; return *address ? 0 : -1; }
int32_t sceKernelMunmap(void *address, size_t length)
{
	if (unmap_calls < 64) { unmaps[unmap_calls].va = (uint64_t)(uintptr_t)address; unmaps[unmap_calls].len = length; }
	unmap_calls++;
	return 0;
}
int32_t sceKernelMapDirectMemory(void **address, size_t length, int protection, int flags, int64_t offset, size_t alignment)
{
	(void)protection; (void)flags; (void)alignment;
	if (map_fail_at && ++map_calls == map_fail_at) return 0x80020023;
	if (!map_fail_at) map_calls++;
	if (map_calls <= 4096) { maps[map_calls - 1].va = (uint64_t)(uintptr_t)*address; maps[map_calls - 1].len = length; maps[map_calls - 1].sdk = offset; }
	return 0;
}
int32_t sceKernelAllocateDirectMemory(int64_t a, int64_t b, size_t c, size_t d, int e, int64_t *f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return -1; }
int32_t sceKernelReleaseDirectMemory(int64_t a, size_t b) { (void)a; (void)b; return 0; }
int64_t sceKernelGetDirectMemorySize(void) { return 0; }

/* The GPU server's mapping of guest RAM at GUEST_VA: eight 64 KiB runs, the 3rd and 4th physically continuous, the others not. */
#define GUEST_VA UINT64_C(0x7000000000)
#define RUN (64 * 1024)
static const int64_t run_physical[8] = {
   100 * (int64_t)MIB, 300 * (int64_t)MIB, 500 * (int64_t)MIB, 500 * (int64_t)MIB + RUN, 20 * (int64_t)MIB, 40 * (int64_t)MIB, 60 * (int64_t)MIB, 80 * (int64_t)MIB,
};
bool
radv_ps5_va_direct_extent(void *data, uint64_t va, int64_t *physical, uint64_t *bytes)
{
	(void)data;
	if (va < GUEST_VA || va >= GUEST_VA + 8 * RUN) return false;
	const uint64_t run = (va - GUEST_VA) / RUN, in = (va - GUEST_VA) % RUN;
	*physical = run_physical[run] + (int64_t)in;
	*bytes = RUN - in;
	return true;
}

static void reset_maps(int fail_at) { map_calls = 0; map_fail_at = fail_at; memset(maps, 0, sizeof(maps)); }
static void reset_unmaps(void) { unmap_calls = 0; memset(unmaps, 0, sizeof(unmaps)); }
static bool unmapped(uint64_t va, uint64_t len)
{
	for (int i = 0; i < unmap_calls && i < 64; i++)
		if (unmaps[i].va == va && unmaps[i].len == len) return true;
	return false;
}

/* a "device": its own lost state; the aperture and the queue are the process's */
struct device { char key; const char *name; };      /* &device is the winsys key, as in the driver */
static bool device_bind(struct device *d, void *va, uint64_t len, const struct radv_ps5_memory *bo, uint64_t off)
{
	if (radv_ps5_device_lost_test(d)) return false;                  /* radv_ps5_buffer_virtual_bind's gate */
	const bool done = ps5_prt_map(va, len, bo, off);
	if (!done) radv_ps5_device_lost_mark(d);                          /* its failure is its own */
	return done;
}
static bool device_submit_ok(struct device *d) { return !radv_ps5_device_lost_test(d); }   /* radv_ps5_cs_submit's gate */

int main(void)
{
	struct device A = { 0, "guest-context-A" }, B = { 0, "compositor-B" };
	uint64_t start = 0, end = 0;
	struct radv_ps5_memory guest_bo, piece_bo, phys_bo;
	struct radv_ps5_direct_piece pieces[2];

	CHECK(ps5_prt_range(&start, &end) && end > start);
	CHECK(aperture_calls == 1);
	/* device A's buffer: a host-pointer import of the guest runs */
	memset(&guest_bo, 0, sizeof(guest_bo));
	guest_bo.cpu = (void *)(uintptr_t)GUEST_VA; guest_bo.bytes = 8 * RUN; guest_bo.physical = -1;
	/* B's buffers */
	memset(&phys_bo, 0, sizeof(phys_bo));
	phys_bo.cpu = (void *)(uintptr_t)0x500000000ull; phys_bo.bytes = 4 * PAGE; phys_bo.physical = 7 * (int64_t)PAGE;
	memset(&piece_bo, 0, sizeof(piece_bo));
	memset(pieces, 0, sizeof(pieces));
	pieces[0].bytes = 2 * PAGE; pieces[0].physical = 11 * (int64_t)PAGE;
	pieces[1].bytes = 2 * PAGE; pieces[1].physical = 31 * (int64_t)PAGE;
	piece_bo.cpu = (void *)(uintptr_t)0x600000000ull; piece_bo.bytes = 4 * PAGE; piece_bo.physical = -1; piece_bo.pieces = pieces; piece_bo.piece_count = 2;

	/* A's bind of guest RAM: one SDK call per physically continuous run (the 3rd and 4th run are one), each at its own direct memory */
	const uint64_t a1 = start + 0x1000000;
	reset_maps(0);
	CHECK(device_bind(&A, (void *)(uintptr_t)a1, 8 * RUN, &guest_bo, 0));
	CHECK(map_calls == 7);
	CHECK(maps[0].va == a1 && maps[0].len == RUN && maps[0].sdk == run_physical[0]);
	CHECK(maps[2].va == a1 + 2 * RUN && maps[2].len == 2 * RUN && maps[2].sdk == run_physical[2]);
	CHECK(maps[6].va == a1 + 7 * RUN && maps[6].len == RUN && maps[6].sdk == run_physical[7]);
	/* a part of it, from inside a run */
	reset_maps(0);
	CHECK(device_bind(&A, (void *)(uintptr_t)(start + 0x1800000), 2 * PAGE, &guest_bo, RUN + PAGE));
	CHECK(map_calls == 1 && maps[0].sdk == run_physical[1] + (int64_t)PAGE && maps[0].len == 2 * PAGE);
	CHECK(device_submit_ok(&A));

	/* the failing bind: the SDK refuses the 3rd map */
	reset_maps(3);
	CHECK(!device_bind(&A, (void *)(uintptr_t)(start + 0x2000000), 8 * RUN, &guest_bo, 0));
	CHECK(radv_ps5_device_lost_test(&A));
	CHECK(!device_submit_ok(&A));                               /* A is lost ... */
	reset_maps(0);
	CHECK(!device_bind(&A, (void *)(uintptr_t)(start + 0x3000000), 4 * PAGE, &phys_bo, 0));   /* ... and refuses further binds */
	CHECK(map_calls == 0);

	/* B is untouched: its binds go through the same aperture, its submits are open */
	CHECK(!radv_ps5_device_lost_test(&B));
	CHECK(device_submit_ok(&B));
	reset_maps(0);
	CHECK(device_bind(&B, (void *)(uintptr_t)(start + 0x4000000), 4 * PAGE, &phys_bo, 0));
	CHECK(map_calls == 1 && maps[0].sdk == 7 * (int64_t)PAGE);
	reset_maps(0);
	CHECK(device_bind(&B, (void *)(uintptr_t)(start + 0x5000000), 4 * PAGE, &piece_bo, 0));
	CHECK(map_calls == 2 && maps[0].sdk == 11 * (int64_t)PAGE && maps[1].sdk == 31 * (int64_t)PAGE);
	CHECK(!radv_ps5_device_lost_test(&B));
	CHECK(aperture_calls == 1);

	/* B rebinds the middle of A's first range with its own buffer: the guest buffer keeps the two ends there */
	reset_maps(0);
	CHECK(device_bind(&B, (void *)(uintptr_t)(a1 + 2 * RUN), 4 * PAGE, &phys_bo, 0));
	/* and an unbind takes the last run of it */
	CHECK(ps5_prt_unmap_to_prt((void *)(uintptr_t)(a1 + 7 * RUN), RUN));
	/* freeing the guest buffer: what is still bound to it goes, the parts other buffers or nothing took over stay as they are */
	reset_unmaps();
	ps5_prt_forget(&guest_bo);
	CHECK(unmapped(a1, 2 * RUN));                                            /* before the rebind */
	CHECK(unmapped(a1 + 2 * RUN + 4 * PAGE, 5 * RUN - 4 * PAGE));            /* after it, up to the unbound last run */
	CHECK(unmapped(start + 0x1800000, 2 * PAGE));                            /* the second bind */
	CHECK(unmapped(start + 0x2000000, 8 * RUN));                             /* the failed bind's range: some of it may hold guest pages */
	CHECK(unmap_calls == 4);
	reset_unmaps();
	ps5_prt_forget(&guest_bo);                                               /* nothing left */
	CHECK(unmap_calls == 0);
	ps5_prt_forget(&phys_bo);                                                /* B's buffers are their own */
	CHECK(unmapped(start + 0x4000000, 4 * PAGE) && unmapped(a1 + 2 * RUN, 4 * PAGE) && unmap_calls == 2);
	reset_unmaps();
	CHECK(ps5_prt_unmap_to_prt((void *)(uintptr_t)(start + 0x5000000), 4 * PAGE));
	reset_unmaps();
	ps5_prt_forget(&piece_bo);                                               /* unbound already */
	CHECK(unmap_calls == 0);

	/* forget: the address of a destroyed device may be the next device's */
	radv_ps5_device_lost_forget(&A);
	CHECK(!radv_ps5_device_lost_test(&A));
	printf("radv prt isolation: %d checks, %d failed\n", checks, failures);
	return failures != 0;
}
