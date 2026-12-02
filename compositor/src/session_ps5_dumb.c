/* Zero-copy 2D scanout windows on the PS5: a dumb BO's guest-RAM runs placed
 * back to back as ordinary SDK direct-memory views of the donated pages.
 *
 * Why not RAMMAP: its windows are raw PTEs without a vm object, and Sony's
 * GPU grant (sceKernelMprotect CPU+GPU, what RADV's host-pointer import does)
 * refuses them (g41). The guest RAM is direct memory this process allocated
 * and donated; the SDK can map the same physical pages like any direct-memory
 * allocation, which is the form RADV and the 3D scanout import already use.
 *
 * Frame offsets are bytes into the CONCATENATION of the donated extents in
 * donation order (the core's frame table). Views exist only while a scanout
 * references them (the compositor holds a gpud ticket until its VkImage is
 * gone) and are unmapped before RAM_RETURN. */
#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION
#include "ps5wl_gpud.h"
#include "ps5wl_donate.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/util/log.h>

#define DUMB_PROT_CPU_GPU_RW 0x33
#define DUMB_MAP_FIXED 0x10
#define DUMB_PAGE 0x4000u

extern int32_t sceKernelReserveVirtualRange(void **address, size_t length, int flags, size_t alignment);
extern int32_t sceKernelMapDirectMemory(void **address, size_t length, int prot, int flags,
                                        int64_t offset, size_t alignment);
extern int32_t sceKernelMunmap(void *address, size_t length);

static struct {
    unsigned n;
    uint64_t guest_bytes;
    struct { uint64_t start, len; int64_t phys; } ext[PS5WL_DONATE_MAX_RUNS];
} dumb;

struct dumb_window { void *base; size_t bytes; };

static int dumb_map(void *opaque, const struct ps5wl_gpud_rammap_run *runs, unsigned nruns,
                    void **base, void **token)
{
    (void)opaque;
    if (!runs || !nruns || !base || !token) return -EINVAL;
    uint64_t total = 0;
    for (unsigned i = 0; i < nruns; i++) {
        if (!runs[i].length || (runs[i].offset & (DUMB_PAGE - 1)) ||
            runs[i].offset > dumb.guest_bytes || runs[i].length > dumb.guest_bytes - runs[i].offset)
            return -EINVAL;
        total += (runs[i].length + DUMB_PAGE - 1) & ~(uint64_t)(DUMB_PAGE - 1);
    }
    struct dumb_window *w = calloc(1, sizeof(*w));
    if (!w) return -ENOMEM;
    void *at = NULL;
    if (sceKernelReserveVirtualRange(&at, (size_t)total, 0, DUMB_PAGE) != 0 || !at ||
        ((uintptr_t)at & (DUMB_PAGE - 1))) {
        free(w);
        return -ENOMEM;
    }
    w->base = at;
    w->bytes = (size_t)total;
    uint8_t *cursor = at;
    for (unsigned i = 0; i < nruns; i++) {
        uint64_t off = runs[i].offset, left = (runs[i].length + DUMB_PAGE - 1) & ~(uint64_t)(DUMB_PAGE - 1);
        while (left) {
            unsigned e = 0;
            while (e < dumb.n && !(off >= dumb.ext[e].start && off - dumb.ext[e].start < dumb.ext[e].len)) e++;
            if (e == dumb.n) goto fail;
            uint64_t in_ext = off - dumb.ext[e].start;
            uint64_t seg = left < dumb.ext[e].len - in_ext ? left : dumb.ext[e].len - in_ext;
            void *view = cursor;
            int rc = sceKernelMapDirectMemory(&view, (size_t)seg, DUMB_PROT_CPU_GPU_RW, DUMB_MAP_FIXED,
                                              dumb.ext[e].phys + (int64_t)in_ext, DUMB_PAGE);
            if (rc || view != (void *)cursor) {
                wlr_log(WLR_ERROR, "dumb scanout: MapDirectMemory run=%u off=%#llx len=%llu rc=%#x",
                        i, (unsigned long long)off, (unsigned long long)seg, (unsigned)rc);
                goto fail;
            }
            cursor += seg;
            off += seg;
            left -= seg;
        }
    }
    *base = w->base;
    *token = w;
    return 0;
fail:
    /* Everything placed so far and the reservation go away together. */
    if (sceKernelMunmap(w->base, w->bytes)) {
        wlr_log(WLR_ERROR, "dumb scanout: rollback unmap failed; window %p retained", w->base);
        *base = w->base;
        *token = w;
    } else {
        free(w);
    }
    return -EIO;
}

static int dumb_unmap(void *opaque, void *token)
{
    (void)opaque;
    struct dumb_window *w = token;
    if (!w) return -EINVAL;
    int rc = sceKernelMunmap(w->base, w->bytes);
    if (rc) return -EIO; /* the view may still reference the pages: retained */
    free(w);
    return 0;
}

int ps5wl_session_dumb_begin(const struct ps5wl_donation *d, uint64_t guest_ram_bytes)
{
    static const struct ps5wl_gpud_dumb_ops ops = {.map = dumb_map, .unmap = dumb_unmap};
    if (!d || !d->n || d->n > PS5WL_DONATE_MAX_RUNS || !guest_ram_bytes || (guest_ram_bytes & 0x3fffu))
        return -EINVAL;
    uint64_t start = 0;
    memset(&dumb, 0, sizeof(dumb));
    for (unsigned i = 0; i < d->n; i++) {
        if (!d->ext[i].len || d->ext[i].phys < 0 || (d->ext[i].len & (DUMB_PAGE - 1)))
            return -EINVAL;
        dumb.ext[i].start = start;
        dumb.ext[i].len = d->ext[i].len;
        dumb.ext[i].phys = d->ext[i].phys;
        start += d->ext[i].len;
    }
    if (guest_ram_bytes > start) return -EINVAL; /* BOOT's RAM lies inside the donation */
    dumb.n = d->n;
    dumb.guest_bytes = guest_ram_bytes;
    return ps5wl_gpud_dumb_enable(&ops, NULL, guest_ram_bytes);
}
#endif
