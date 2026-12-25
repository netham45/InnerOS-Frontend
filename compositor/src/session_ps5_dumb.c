/* Guest pages for the GPU on the PS5 (gpud's mapping backend, ps5wl_gpud_guest_ops): ranges of the donated guest RAM mapped as ordinary
 * SDK direct-memory views of those pages, CPU and GPU read/write.  gpud places the runs of a dumb scanout, a guest-page texture or
 * buffer, a Venus guest allocation or a pool chunk back to back in one reserved range through these calls.
 *
 * Why not RAMMAP: its windows are raw PTEs without a vm object, and Sony's GPU grant (sceKernelMprotect CPU+GPU, what RADV's host-pointer
 * import does) refuses them (g41).  The guest RAM is direct memory this process allocated and donated; the SDK can map the same physical
 * pages like any direct-memory allocation, which is the form RADV and the 3D scanout import already use.
 *
 * Offsets are bytes into the CONCATENATION of the donated extents in donation order (the core's frame table).  gpud unmaps every view
 * before the core's HALT releases the RAM.  All GPU memory is guest pages: gpud's arena (its devices' memory) is the pool chunks the guest
 * gives, mapped here like the rest. */
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
#include "ps5wl_gpud.h"
#include "ps5wl_donate.h"
#include "runtime.h"
#include "lkl_core_abi.h"

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <wlr/util/log.h>

#define GUEST_PROT_CPU_GPU_RW 0x33
#define GUEST_MAP_FIXED 0x10
#define GUEST_PAGE 0x4000u
#define LEAF_BYTES ((uint64_t)2 << 20)
/* Where the search for a guest range starts: above everything else the process places (the system's default window below 0x800000000 with RADV's 32-bit
 * window in it, the PRT aperture at 0x1000000000 and RADV's device-memory region up to here), and far below 2^47, the end of what the GPU reaches.  The
 * default window has no hole for gpud's arena, and guest ranges there would take the addresses RADV's 32-bit buffers need. */
#define GUEST_VA_START UINT64_C(0x8000000000)

extern int32_t sceKernelReserveVirtualRange(void **address, size_t length, int flags, size_t alignment);
extern int32_t sceKernelMapDirectMemory(void **address, size_t length, int prot, int flags,
                                        int64_t offset, size_t alignment);
extern int32_t sceKernelMunmap(void *address, size_t length);
extern int32_t sceKernelAllocateDirectMemory(int64_t search_start, int64_t search_end, size_t length, size_t alignment, int memory_type,
                                             int64_t *physical_start);
extern int32_t sceKernelReleaseDirectMemory(int64_t start, size_t length);
extern int64_t sceKernelGetDirectMemorySize(void);
extern int ps5wl_core_ctl(unsigned op, void *args);

static struct {
    unsigned n;
    uint64_t guest_bytes;
    struct { uint64_t start, len; int64_t phys; } ext[PS5WL_DONATE_MAX_RUNS];
} guest;

/* 2 MiB of direct memory of this process, zeroed, that stands behind every address gpud keeps without guest pages: a GPU access to a hole stops
 * the PS5's GPU for good, and games read memory they freed (gpu-server/core/gpud_guest_va.h).  At its own offset in each 2 MiB of addresses, so a
 * whole 2 MiB is one large leaf.  -1: there is none, and such addresses are holes. */
#define SPARE_BYTES LEAF_BYTES
#define SPARE_TYPE 12          /* the type of RADV's and the display's memory */
static int64_t spare = -1;

static bool page_aligned(uint64_t value) { return !(value & (GUEST_PAGE - 1)); }

static void spare_begin(void)
{
    int64_t phys;
    void *view = NULL;
    if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), SPARE_BYTES, SPARE_BYTES, SPARE_TYPE, &phys)) {
        wlr_log(WLR_ERROR, "guest pages: no spare block: an access of the GPU to freed memory will stop it");
        return;
    }
    if (sceKernelMapDirectMemory(&view, SPARE_BYTES, GUEST_PROT_CPU_GPU_RW, 0, phys, SPARE_BYTES)) {
        wlr_log(WLR_ERROR, "guest pages: the spare block is not mapped: an access of the GPU to freed memory will stop it");
        (void)sceKernelReleaseDirectMemory(phys, SPARE_BYTES);
        return;
    }
    memset(view, 0, SPARE_BYTES);
    for (uint64_t at = 0; at < SPARE_BYTES; at += 64) __builtin_ia32_clflush((char *)view + at);
    __builtin_ia32_mfence();
    (void)sceKernelMunmap(view, SPARE_BYTES);
    spare = phys;
}

static int guest_reserve(void *opaque, uint64_t bytes, uint64_t alignment, void **va)
{
    (void)opaque;
    void *at = (void *)(uintptr_t)GUEST_VA_START;
    if (!bytes || !page_aligned(bytes) || alignment < GUEST_PAGE || (alignment & (alignment - 1)))
        return -EINVAL;
    int32_t rc = sceKernelReserveVirtualRange(&at, (size_t)bytes, 0, (size_t)alignment);
    if (rc) {
        const int32_t high = rc;
        at = NULL;               /* anywhere */
        rc = sceKernelReserveVirtualRange(&at, (size_t)bytes, 0, (size_t)alignment);
        wlr_log(WLR_ERROR, "guest pages: no address range of %llu bytes from %#llx rc=%#x, anywhere rc=%#x",
                (unsigned long long)bytes, (unsigned long long)GUEST_VA_START, (unsigned)high, (unsigned)rc);
        if (rc) return -ENOMEM;
    }
    if (!at || ((uintptr_t)at & (alignment - 1))) {
        wlr_log(WLR_ERROR, "guest pages: range of %llu bytes reserved at %p, not aligned to %#llx", (unsigned long long)bytes, at,
                (unsigned long long)alignment);
        if (at) (void)sceKernelMunmap(at, (size_t)bytes);
        return -ENOMEM;
    }
    *va = at;
    return 0;
}

/* The system's page-table pool (domain 0, fixed size, shared with the whole OS) can take the tables of a mapping of `bytes`, one per 2 MiB and
 * one more, and still keep its floor.  Refusing here fails one GPU allocation; an empty pool panics the console. */
static bool map_room(uint64_t bytes)
{
    struct lkl_ctl_ram_args args = {.size = sizeof(args), .cmd = LKL_RAM_MAP_ROOM, .donated = bytes};
    return ps5wl_core_ctl(LKL_CTL_RAM, &args) == 0 && args.taken == 1;
}

static int guest_room(void *opaque, uint64_t bytes)
{
    (void)opaque;
    return map_room(bytes);
}

/* The direct memory behind guest RAM at `offset`, and how much of `bytes` it holds in one piece; 0: none. */
static uint64_t guest_piece(uint64_t offset, uint64_t bytes, int64_t *phys)
{
    for (unsigned e = 0; e < guest.n; e++) {
        if (offset < guest.ext[e].start || offset - guest.ext[e].start >= guest.ext[e].len) continue;
        const uint64_t in_ext = offset - guest.ext[e].start, rest = guest.ext[e].len - in_ext;
        *phys = guest.ext[e].phys + (int64_t)in_ext;
        return bytes < rest ? bytes : rest;
    }
    return 0;
}

/* The page-table pages the views of [offset, offset + bytes) at va can take: a whole 2 MiB of addresses over 2 MiB of memory at the same offset in
 * its own 2 MiB is one large leaf and takes none (3 GiB of them took 3 pages on the console), every other 2 MiB block touched takes one, and
 * each GiB one more above them. */
static uint64_t guest_tables(uintptr_t va, uint64_t offset, uint64_t bytes)
{
    uint64_t tables = bytes >> 30;
    while (bytes) {
        int64_t phys;
        const uint64_t seg = guest_piece(offset, bytes, &phys);
        if (!seg) break;
        const uint64_t blocks = ((va + seg - 1) >> 21) - (va >> 21) + 1;
        if ((va ^ (uint64_t)phys) & (LEAF_BYTES - 1)) {
            tables += blocks;
        } else {
            const bool head = va & (LEAF_BYTES - 1), tail = (va + seg) & (LEAF_BYTES - 1);
            tables += blocks == 1 ? head || tail : (uint64_t)head + tail;
        }
        va += seg;
        offset += seg;
        bytes -= seg;
    }
    return tables;
}

static int guest_map(void *opaque, void *va, uint64_t offset, uint64_t bytes)
{
    (void)opaque;
    if (!bytes || !page_aligned(offset) || !page_aligned(bytes) || !page_aligned((uintptr_t)va) ||
        offset > guest.guest_bytes || bytes > guest.guest_bytes - offset)
        return -EINVAL;
    if (!map_room(guest_tables((uintptr_t)va, offset, bytes) * LEAF_BYTES)) return -ENOMEM;
    uint8_t *cursor = va;
    while (bytes) {
        int64_t phys;
        const uint64_t seg = guest_piece(offset, bytes, &phys);
        if (!seg) return -EINVAL;
        void *view = cursor;
        const int rc = sceKernelMapDirectMemory(&view, (size_t)seg, GUEST_PROT_CPU_GPU_RW, GUEST_MAP_FIXED,
                                                phys, GUEST_PAGE);
        if (rc || view != (void *)cursor) {
            wlr_log(WLR_ERROR, "guest pages: MapDirectMemory off=%#llx len=%llu rc=%#x",
                    (unsigned long long)offset, (unsigned long long)seg, (unsigned)rc);
            /* gpud unmaps the whole range it was placing, including what this call placed */
            return -ENOMEM;
        }
        cursor += seg;
        offset += seg;
        bytes -= seg;
    }
    return 0;
}

static int guest_unmap(void *opaque, void *va, uint64_t bytes, bool keep)
{
    (void)opaque;
    if (!keep)
        return sceKernelMunmap(va, (size_t)bytes) ? -EIO : 0; /* the views may still reference the pages */
    /* The spare block, or without it a reservation, goes straight over the live views: the range never has a hole another thread's mapping could
     * land in, and the arena's chunk i stays at base + i * 64 MiB. */
    uint8_t *cursor = va;
    while (bytes && spare >= 0) {
        const uint64_t in = (uintptr_t)cursor & (SPARE_BYTES - 1);
        const uint64_t seg = bytes < SPARE_BYTES - in ? bytes : SPARE_BYTES - in;
        void *view = cursor;
        if (sceKernelMapDirectMemory(&view, (size_t)seg, GUEST_PROT_CPU_GPU_RW, GUEST_MAP_FIXED, spare + (int64_t)in, GUEST_PAGE) ||
            view != (void *)cursor)
            break;
        cursor += seg;
        bytes -= seg;
    }
    if (!bytes) return 0;
    void *at = cursor;
    if (sceKernelReserveVirtualRange(&at, (size_t)bytes, GUEST_MAP_FIXED, GUEST_PAGE) != 0 || at != (void *)cursor) {
        wlr_log(WLR_ERROR, "guest pages: reserving %p+%llu over its views failed", (void *)cursor, (unsigned long long)bytes);
        return -EIO;
    }
    return 0;
}

int ps5wl_session_dumb_begin(const struct ps5wl_donation *d, uint64_t guest_ram_bytes)
{
    static const struct ps5wl_gpud_guest_ops ops = {.reserve = guest_reserve, .map = guest_map, .unmap = guest_unmap,
                                                    .room = guest_room};
    if (!d || !d->n || d->n > PS5WL_DONATE_MAX_RUNS || !guest_ram_bytes || !page_aligned(guest_ram_bytes))
        return -EINVAL;
    const bool enabled = guest.n != 0;   /* a later session: new extents, the same backend */
    uint64_t start = 0;
    for (unsigned i = 0; i < d->n; i++) {
        if (!d->ext[i].len || d->ext[i].phys < 0 || !page_aligned(d->ext[i].len))
            return -EINVAL;
        guest.ext[i].start = start;
        guest.ext[i].len = d->ext[i].len;
        guest.ext[i].phys = d->ext[i].phys;
        start += d->ext[i].len;
    }
    if (guest_ram_bytes > start) return -EINVAL; /* BOOT's RAM lies inside the donation */
    guest.n = d->n;
    guest.guest_bytes = guest_ram_bytes;
    if (enabled) return 0;
    spare_begin();
    return ps5wl_gpud_guest_enable(&ops, NULL);
}
#endif
