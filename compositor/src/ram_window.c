#include "ram_window.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#define GROUP 0x4000u

static inline __attribute__((unused)) uint64_t round_group(uint64_t n) { return (n + GROUP - 1) & ~(uint64_t)(GROUP - 1); }

#if defined(PS5WL_PS5) && defined(PS5WL_SESSION) && PS5WL_SESSION && defined(PS5WL_DONATE_MIB) && PS5WL_DONATE_MIB > 0
#include "ps5log.h"
#include "ps5wl_donate.h"

#include <pthread.h>

#define PROT_CPU_GPU_RW 0x33
#define MAP_FIXED_SDK 0x10

extern int32_t sceKernelReserveVirtualRange(void **address, size_t length, int flags, size_t alignment);
extern int32_t sceKernelMapDirectMemory(void **address, size_t length, int prot, int flags, int64_t offset, size_t alignment);
extern int32_t sceKernelMunmap(void *address, size_t length);

static struct {
    pthread_mutex_t lock;
    unsigned n;
    uint64_t bytes;
    struct { uint64_t start, len; int64_t phys; } ext[PS5WL_DONATE_MAX_RUNS];
} table = { .lock = PTHREAD_MUTEX_INITIALIZER };

struct window { void *base; size_t bytes; };

int ps5wl_ram_window_begin(const struct ps5wl_donation *d)
{
    if (!d || !d->n || d->n > PS5WL_DONATE_MAX_RUNS) return -EINVAL;
    uint64_t start = 0;
    pthread_mutex_lock(&table.lock);
    table.n = 0;
    for (unsigned i = 0; i < d->n; i++) {
        if (!d->ext[i].len || d->ext[i].phys < 0 || (d->ext[i].len & (GROUP - 1))) {
            pthread_mutex_unlock(&table.lock);
            return -EINVAL;
        }
        table.ext[i].start = start;
        table.ext[i].len = d->ext[i].len;
        table.ext[i].phys = d->ext[i].phys;
        start += d->ext[i].len;
    }
    table.n = d->n;
    table.bytes = start;
    pthread_mutex_unlock(&table.lock);
    return 0;
}

int ps5wl_ram_window_map(const struct lkl_gpu_run *runs, unsigned nruns, void **window, size_t *bytes, void **token)
{
    if (!runs || !nruns || !window || !bytes || !token) return -EINVAL;
    uint64_t total = 0;
    pthread_mutex_lock(&table.lock);
    const uint64_t guest = table.bytes;
    if (!table.n) { pthread_mutex_unlock(&table.lock); return -ENOTSUP; }
    for (unsigned i = 0; i < nruns; i++) {
        if (!runs[i].length || (runs[i].offset & (GROUP - 1)) || (i + 1 < nruns && (runs[i].length & (GROUP - 1))) ||
                runs[i].offset > guest || round_group(runs[i].length) > guest - runs[i].offset) {
            pthread_mutex_unlock(&table.lock);
            return -EINVAL;
        }
        total += round_group(runs[i].length);
    }
    struct window *w = calloc(1, sizeof(*w));
    void *at = NULL;
    if (!w || sceKernelReserveVirtualRange(&at, (size_t)total, 0, GROUP) != 0 || !at || ((uintptr_t)at & (GROUP - 1))) {
        pthread_mutex_unlock(&table.lock);
        free(w);
        return -ENOMEM;
    }
    w->base = at;
    w->bytes = (size_t)total;
    uint8_t *cursor = at;
    for (unsigned i = 0; i < nruns; i++) {
        uint64_t off = runs[i].offset, left = round_group(runs[i].length);
        while (left) {
            unsigned e = 0;
            while (e < table.n && !(off >= table.ext[e].start && off - table.ext[e].start < table.ext[e].len)) e++;
            if (e == table.n) goto fail;
            const uint64_t in_ext = off - table.ext[e].start;
            const uint64_t seg = left < table.ext[e].len - in_ext ? left : table.ext[e].len - in_ext;
            void *view = cursor;
            const int rc = sceKernelMapDirectMemory(&view, (size_t)seg, PROT_CPU_GPU_RW, MAP_FIXED_SDK,
                                                    table.ext[e].phys + (int64_t)in_ext, GROUP);
            if (rc || view != (void *)cursor) {
                ps5log("ram window: MapDirectMemory run=%u off=%#llx len=%llu rc=%#x", i, (unsigned long long)off, (unsigned long long)seg, (unsigned)rc);
                goto fail;
            }
            cursor += seg;
            off += seg;
            left -= seg;
        }
    }
    pthread_mutex_unlock(&table.lock);
    *window = w->base;
    *bytes = w->bytes;
    *token = w;
    return 0;
fail:
    /* everything placed so far and the reservation go away together */
    if (sceKernelMunmap(w->base, w->bytes)) ps5log("ram window: rollback unmap failed; window %p retained", w->base);
    else free(w);
    pthread_mutex_unlock(&table.lock);
    return -EIO;
}

void ps5wl_ram_window_unmap(void *token)
{
    struct window *w = token;
    if (!w) return;
    if (sceKernelMunmap(w->base, w->bytes)) {
        ps5log("ram window: unmap %p failed: the views may still reference the pages, retained", w->base);
        return;
    }
    free(w);
}

#elif defined(PS5WL_PS5)               /* a session without a RAM donation: the guest's pages are not direct memory this process owns, nothing can be mapped for the GPU */

int ps5wl_ram_window_begin(const struct ps5wl_donation *d)
{
    (void)d;
    return -ENOTSUP;
}

int ps5wl_ram_window_map(const struct lkl_gpu_run *runs, unsigned nruns, void **window, size_t *bytes, void **token)
{
    (void)runs; (void)nruns; (void)window; (void)bytes; (void)token;
    return -ENOTSUP;
}

void ps5wl_ram_window_unmap(void *token)
{
    (void)token;
}

#else /* the Linux host build */

int ps5wl_ram_window_begin(const struct ps5wl_donation *d)
{
    (void)d;
    return -ENOTSUP;
}

int ps5wl_ram_window_map(const struct lkl_gpu_run *runs, unsigned nruns, void **window, size_t *bytes, void **token)
{
    if (!runs || !nruns || !window || !bytes || !token) return -EINVAL;
    if (nruns != 1) return -ENOTSUP;                    /* runs cannot be stitched back to back without remapping: never a copy */
    if (!runs[0].length || ((uintptr_t)runs[0].ptr & (GROUP - 1)) || (runs[0].offset & (GROUP - 1))) return -EINVAL;
    *window = runs[0].ptr;                              /* addressable in this process and GPU-importable as it is */
    *bytes = (size_t)round_group(runs[0].length);
    *token = NULL;
    return 0;
}

void ps5wl_ram_window_unmap(void *token)
{
    (void)token;
}
#endif
