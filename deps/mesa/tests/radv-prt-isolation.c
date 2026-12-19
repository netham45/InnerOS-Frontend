/* radv-prt-isolation.c: one device's failed sparse bind must not take the PRT aperture, or the other devices, down (pf183).
 *
 * Compiles the REAL winsys/ps5/radv_ps5_prt.c with -D__PROSPERO__ against a mocked SDK (sceKernelMapDirectMemory & co: every call is recorded, a chosen call fails), and the per-device lost state (radv_ps5_device_lost_*, in radv_ps5_prt.c),
 * radv_ps5_buffer_virtual_bind() and radv_ps5_cs_submit() consult.  Two "devices" share the process's aperture and its one queue, exactly as the compositor's Zink device and a Venus context do:
 *   - device A binds a balloon-backed buffer (groups, no pieces, no physical) whose SDK map fails halfway: its bind returns false, A is lost: its next bind and submit are refused;
 *   - device B, afterwards, binds a piece buffer and a physical buffer into the same aperture and both succeed; B's submit gate is open; the aperture is still ready (the failed bind did not latch it);
 *   - a balloon buffer binds, range by range, when the SDK answers (the same case, the failure removed).
 * Mutants (the old behaviour): prt_op_failed -> prt_fail (aperture latched), or the bind failure marking a process-wide state, fail the checks below.
 *
 * Build (from a patched Mesa tree, root MESA):
 *   gcc -std=gnu11 -O1 -g -Wall -D__PROSPERO__ -rdynamic -I MESA/src/amd/vulkan/winsys/ps5 -I MESA/src -I MESA/src/util -I MESA/src/amd/vulkan -I MESA/include \
 *       deps/mesa/tests/radv-prt-isolation.c MESA/src/amd/vulkan/winsys/ps5/radv_ps5_prt.c -lpthread -ldl -o radv-prt-isolation */
#include "radv_ps5_platform.h"
#include "radv_ps5_direct_ranges.h"
#include "radv_ps5_metrics.h"
#include "ps5_balloon_heap.h"
#include <stdio.h>
#include <string.h>

struct ps5m_sce_stat ps5m_sce[PS5M_SCE_COUNT];
void radv_ps5_cpu_flush(const void *address, size_t bytes) { (void)address; (void)bytes; }

#define PAGE RADV_PS5_PAGE_BYTES
static int failures, checks;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

/* ---- mocked SDK ---- */
static int map_calls, map_fail_at;                    /* map_fail_at: the N-th MapDirectMemory since the last reset fails (0 = never) */
static struct { uint64_t va, len; int64_t sdk; } maps[4096];
static int32_t aperture_calls;
int32_t sceKernelSetPrtAperture(uint32_t id, uint64_t start, uint64_t bytes) { (void)id; (void)start; (void)bytes; aperture_calls++; return 0; }
int32_t sceKernelReserveVirtualRange(void **address, size_t length, int flags, size_t alignment) { (void)length; (void)flags; (void)alignment; return *address ? 0 : -1; }
int32_t sceKernelMunmap(void *address, size_t length) { (void)address; (void)length; return 0; }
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

static void reset_maps(int fail_at) { map_calls = 0; map_fail_at = fail_at; memset(maps, 0, sizeof(maps)); }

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
	struct ps5_balloon_group groups[8];
	struct radv_ps5_memory balloon_bo, piece_bo, phys_bo;
	struct radv_ps5_direct_piece pieces[2];

	CHECK(ps5_prt_range(&start, &end) && end > start);
	CHECK(aperture_calls == 1);
	/* device A's buffer: 8 balloon groups, none adjacent in the SDK's memory */
	memset(groups, 0, sizeof(groups));
	for (int i = 0; i < 8; i++) { groups[i].taken = true; groups[i].sdk_offset = (uint64_t)(100 + 5 * i) * PS5_BALLOON_GROUP_BYTES; }
	memset(&balloon_bo, 0, sizeof(balloon_bo));
	balloon_bo.cpu = (void *)(uintptr_t)0x400000000ull; balloon_bo.bytes = 8 * PS5_BALLOON_GROUP_BYTES; balloon_bo.physical = -1;
	balloon_bo.balloon = groups; balloon_bo.balloon_count = 8;
	/* B's buffers */
	memset(&phys_bo, 0, sizeof(phys_bo));
	phys_bo.cpu = (void *)(uintptr_t)0x500000000ull; phys_bo.bytes = 4 * PAGE; phys_bo.physical = 7 * (int64_t)PAGE;
	memset(&piece_bo, 0, sizeof(piece_bo));
	memset(pieces, 0, sizeof(pieces));
	pieces[0].bytes = 2 * PAGE; pieces[0].physical = 11 * (int64_t)PAGE;
	pieces[1].bytes = 2 * PAGE; pieces[1].physical = 31 * (int64_t)PAGE;
	piece_bo.cpu = (void *)(uintptr_t)0x600000000ull; piece_bo.bytes = 4 * PAGE; piece_bo.physical = -1; piece_bo.pieces = pieces; piece_bo.piece_count = 2;

	/* A's balloon bind works when the SDK answers: one SDK call per group (none adjacent), each at its own offset */
	reset_maps(0);
	CHECK(device_bind(&A, (void *)(uintptr_t)(start + 0x1000000), 8 * PS5_BALLOON_GROUP_BYTES, &balloon_bo, 0));
	CHECK(map_calls == 8);
	for (int i = 0; i < 8; i++) CHECK(maps[i].len == PS5_BALLOON_GROUP_BYTES && maps[i].sdk == (int64_t)groups[i].sdk_offset && maps[i].va == start + 0x1000000 + (uint64_t)i * PS5_BALLOON_GROUP_BYTES);
	CHECK(device_submit_ok(&A));

	/* the failing bind: the SDK refuses the 3rd map */
	reset_maps(3);
	CHECK(!device_bind(&A, (void *)(uintptr_t)(start + 0x2000000), 8 * PS5_BALLOON_GROUP_BYTES, &balloon_bo, 0));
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
	/* the aperture was not re-initialised or latched: a failed UNBIND of a range does not latch it either */
	CHECK(aperture_calls == 1);
	CHECK(ps5_prt_unmap_to_prt((void *)(uintptr_t)(start + 0x4000000), 4 * PAGE));
	/* forget: the address of a destroyed device may be the next device's */
	radv_ps5_device_lost_forget(&A);
	CHECK(!radv_ps5_device_lost_test(&A));
	printf("radv prt isolation: %d checks, %d failed\n", checks, failures);
	return failures != 0;
}
