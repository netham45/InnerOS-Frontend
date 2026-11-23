/* Host stand-in for the LKL core's RAMMAP ctl plus the PS5 SDK's address-range
 * reservation, shared by the adapter test and the gpud in-place host test.
 * The guest memfd is shared between this fake core and every mapped window:
 * writing through an iov MUST alter guest RAM, never a copy.
 * Raw-PTE model: MAP enters PTEs into a (reserved) range and refuses a present
 * group; UNMAP removes the PTEs but the reservation stays. Include once, after
 * ps5wl_rammap.h (LKL_CTL_RAMMAP and friends). */
#ifndef PS5WL_RAMMAP_FAKE_CORE_H
#define PS5WL_RAMMAP_FAKE_CORE_H
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>

static uint64_t fake_ram;
static int guest_fd, live, fail_map, fail_unmap, arm_count, done_count;
static atomic_bool frame_ready;
static unsigned barrier;
#ifndef FAKE_MAPPINGS
#define FAKE_MAPPINGS 65536   /* the console's table is 4096 slots (g44); the host fake is larger so capacity work can be tested */
#endif
static unsigned map_hwm;                        /* slots ever used: scans stop here */
static struct { uint64_t va, length; } mappings[FAKE_MAPPINGS];
/* The PS5 SDK's reservation (an entry with no backing): host stand-in. */
int32_t sceKernelReserveVirtualRange(void **address, size_t length, int flags, size_t alignment) {
    (void)flags; (void)alignment;
    /* The SDK honors the alignment argument; trim the over-allocation. */
    size_t over = length + alignment;
    char *p = mmap(NULL, over, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return -1;
    char *a = (char *)(((uintptr_t)p + alignment - 1) & ~(uintptr_t)(alignment - 1));
    if (a > p) munmap(p, (size_t)(a - p));
    if (p + over > a + length) munmap(a + length, (size_t)(p + over - (a + length)));
    *address = a;
    return 0;
}
int ps5wl_core_ctl(unsigned operation, void *argument) {
    struct lkl_ctl_rammap_args *a = argument;
    if (operation != LKL_CTL_RAMMAP || a->size != sizeof(*a)) return -EINVAL;
    if ((a->cmd == LKL_RAMMAP_QUERY || a->cmd == LKL_RAMMAP_MAP) &&
        !atomic_load(&frame_ready)) return -ENXIO;
    switch (a->cmd) {
    case LKL_RAMMAP_MAP: {
        if (fail_map) { fail_map--; return -EIO; }
        /* Host fault injection for gpud tests: the file named by
         * GPUD_HOST_FAILMAP_FILE holds "<skip> <fail>": the first <skip> MAP
         * calls succeed, the next <fail> return -ENOMEM (a Sony page-table
         * floor refusal), then maps work again. */
        {
            const char *path = getenv("GPUD_HOST_FAILMAP_FILE");
            FILE *f = path ? fopen(path, "r+") : NULL;
            if (f) {
                unsigned skip = 0, fail = 0;
                if (fscanf(f, "%u %u", &skip, &fail) == 2 && (skip || fail)) {
                    int refuse = !skip;
                    if (skip) skip--; else fail--;
                    rewind(f);
                    fprintf(f, "%u %u      \n", skip, fail);
                    fclose(f);
                    if (refuse) return -ENOMEM;
                } else {
                    fclose(f);
                }
            }
        }
        if (!a->count || a->count > LKL_RAMMAP_MAX_SEGS || (a->va & 0x3fff)) return -EINVAL;
        unsigned slot = 0;
        while (slot < map_hwm && mappings[slot].length) slot++;
        if (slot == FAKE_MAPPINGS) return -ENOMEM;
        if (slot == map_hwm) map_hwm++;
        uint64_t at = a->va;
        for (unsigned i = 0; i < a->count; i++) {
            if (!a->seg[i].len || ((a->seg[i].len | a->seg[i].frame_off) & 0x3fff) ||
                a->seg[i].frame_off > fake_ram || a->seg[i].len > fake_ram - a->seg[i].frame_off)
                return -EINVAL;
            /* Raw-PTE model: the core enters PTEs into the (reserved) range and
             * refuses a present group; the VM entry itself is never replaced. */
            for (unsigned m = 0; m < map_hwm; m++)
                if (mappings[m].length && at < mappings[m].va + mappings[m].length &&
                    mappings[m].va < at + a->seg[i].len) {
                    if (at > a->va) mmap((void *)(uintptr_t)a->va, at - a->va, PROT_NONE,
                                         MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
                    return -EEXIST;
                }
            void *p = mmap((void *)(uintptr_t)at, a->seg[i].len,
                           PROT_READ | ((a->flags & LKL_RAMMAP_F_WRITE) ? PROT_WRITE : 0),
                           MAP_SHARED | MAP_FIXED, guest_fd, (off_t)a->seg[i].frame_off);
            if (p == MAP_FAILED || p != (void *)(uintptr_t)at) {
                if (at > a->va) mmap((void *)(uintptr_t)a->va, at - a->va, PROT_NONE,
                                     MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
                return -EEXIST;
            }
            at += a->seg[i].len;
        }
        mappings[slot].va = a->va;
        mappings[slot].length = at - a->va;
        live++;
        break;
    }
    case LKL_RAMMAP_UNMAP:
        if (fail_unmap) { fail_unmap--; return -EIO; }
        for (unsigned i = 0; i < map_hwm; i++) if (mappings[i].length && mappings[i].va == a->va) {
            /* PTEs removed; the reservation (VM entry) stays. */
            mmap((void *)(uintptr_t)a->va, mappings[i].length, PROT_NONE,
                 MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
            mappings[i].length = 0;
            live--;
            return 0;
        }
        return -ENOENT;
    case LKL_RAMMAP_QUERY: break;
    case LKL_RAMMAP_QUIESCE_ARM:
        if (live || arm_count++) return -EBUSY;
        barrier = LKL_RAMMAP_Q_ARMED;
        break;
    case LKL_RAMMAP_QUIESCE_DONE:
        if (!(barrier & LKL_RAMMAP_Q_REQUESTED) || live) return -EBUSY;
        barrier |= LKL_RAMMAP_Q_DONE;
        done_count++;
        break;
    case LKL_RAMMAP_QUIESCE_FAIL: barrier |= LKL_RAMMAP_Q_FAILED; break;
    default: return -EINVAL;
    }
    a->nmaps = live;
    a->quiesce = barrier;
    return 0;
}

#endif
