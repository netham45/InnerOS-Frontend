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
#include <pthread.h>
#include <unistd.h>

static uint64_t fake_ram;
static int guest_fd, live, fail_map, fail_unmap, arm_count, done_count;
static atomic_bool frame_ready;
static unsigned barrier;
#ifndef FAKE_MAPPINGS
#define FAKE_MAPPINGS 65536   /* the console's table is 4096 slots (g44); the host fake is larger so capacity work can be tested */
#endif
static unsigned map_hwm;                        /* slots ever used: scans stop here */
static struct { uint64_t va, length; } mappings[FAKE_MAPPINGS];
/* The core's windows: 1 GiB of the process's reserved arena whose PDPE the core owns; MAP only inside one. */
static uint64_t fake_wins[8];
static unsigned fake_nwins;
static int fake_win_of(uint64_t va, uint64_t bytes) {
    for (unsigned w = 0; w < fake_nwins; w++)
        if (va >= fake_wins[w] && va - fake_wins[w] < LKL_RAMMAP_WINDOW_BYTES && bytes <= LKL_RAMMAP_WINDOW_BYTES - (va - fake_wins[w]))
            return (int)w;
    return -1;
}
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
/* The window range handed back to the core before its first OPEN.  A real munmap would leave a 1 GiB hole until the fake OPEN/MAP put the window there, and every other thread of the process
 * (vrend, Zink, lavapipe, malloc) is free to mmap its next large allocation into it: the fake MAP then replaces that thread's memory (MAP_FIXED) with the guest file and a texture or buffer
 * reads back zeros, a heap chunk is clobbered, free() aborts (munmap_chunk(): invalid pointer; 1 run in 4 of tests/vtest-video-upload.py with a 1920x1080 frame).  The core's own vm_map_insert
 * (core/target/ps5/ps5_ram.c, ps5_ram_window_open) refuses a range anything holds (KERN_NO_SPACE = EEXIST), so the real console fails cleanly instead; the stand-in holds the range the
 * whole time by replacing it in place (nothing can map into it), the same state the core's object-less, protection-NONE entry has. */
int32_t sceKernelMunmap(void *address, size_t length) {
    return mmap(address, length, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED ? -1 : 0;
}
/* Host HALT model for the gpud quiesce tests, inert unless its env is set.
 * GPUD_HOST_HALT_REQUEST_FILE appearing = core HALT began: the barrier becomes REQUESTED.
 * GPUD_HOST_DEAD_FILE closes MAP admission without revoking existing
 * frames. GPUD_HOST_BAD_QUERY_FILE injects the old erroneous ENXIO.
 * GPUD_HOST_FRAME_GONE_FILE appearing = HALT began and the core then released guest RAM
 * exactly as lkl_host_mem_release does: REQUESTED, every mapping revoked (PTEs gone, no live
 * window), frame_ready=false so QUERY/MAP answer -ENXIO. Done in one step under a lock, so a
 * poller can never observe REQUESTED with the windows still live. UNMAPs that arrive after that
 * are counted (a window the core already revoked can only answer ENOENT). */
static atomic_bool fake_gone;
static atomic_int unmap_after_gone;
static pthread_mutex_t fake_gone_lock = PTHREAD_MUTEX_INITIALIZER;
static void fake_core_poll_triggers(void) {
    const char *request = getenv("GPUD_HOST_HALT_REQUEST_FILE");
    const char *gone = getenv("GPUD_HOST_FRAME_GONE_FILE");
    if (request && !(barrier & LKL_RAMMAP_Q_REQUESTED) && !access(request, F_OK))
        barrier |= LKL_RAMMAP_Q_REQUESTED;
    if (!gone || atomic_load(&fake_gone) || access(gone, F_OK)) return;
    pthread_mutex_lock(&fake_gone_lock);
    if (!atomic_load(&fake_gone)) {
        unsigned revoked = 0;
        barrier |= LKL_RAMMAP_Q_REQUESTED;
        for (unsigned i = 0; i < map_hwm; i++) if (mappings[i].length) {
            mmap((void *)(uintptr_t)mappings[i].va, mappings[i].length, PROT_NONE,
                 MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
            mappings[i].length = 0;
            revoked++;
        }
        live = 0;
        fake_nwins = 0;
        atomic_store(&frame_ready, false);
        atomic_store(&fake_gone, true);
        fprintf(stderr, "fake core: guest RAM released, %u windows revoked, QUERY now ENXIO\n", revoked);
    }
    pthread_mutex_unlock(&fake_gone_lock);
}
int ps5wl_core_ctl(unsigned operation, void *argument) {
    struct lkl_ctl_rammap_args *a = argument;
    fake_core_poll_triggers();
    if (operation != LKL_CTL_RAMMAP || a->size != sizeof(*a)) return -EINVAL;
    if (a->cmd == LKL_RAMMAP_QUERY || a->cmd == LKL_RAMMAP_MAP || a->cmd == LKL_RAMMAP_WINDOW_OPEN) {
        const char *path = getenv(a->cmd == LKL_RAMMAP_QUERY ?
                                  "GPUD_HOST_BAD_QUERY_FILE" : "GPUD_HOST_DEAD_FILE");
        if (!atomic_load(&frame_ready) || (path && !access(path, F_OK)))
            return -ENXIO;
    }
    switch (a->cmd) {
    case LKL_RAMMAP_WINDOW_OPEN:
        if (a->va & (LKL_RAMMAP_WINDOW_BYTES - 1)) return -EINVAL;
        if (fake_win_of(a->va, 1) >= 0) return -EEXIST;
        if (fake_nwins == sizeof(fake_wins) / sizeof(fake_wins[0])) return -ENOMEM;
        fake_wins[fake_nwins++] = a->va;
        break;
    case LKL_RAMMAP_WINDOW_CLOSE: {
        int w = fake_win_of(a->va, 1);
        if (w < 0 || fake_wins[w] != a->va) return -ENOENT;
        for (unsigned i = 0; i < map_hwm; i++) if (mappings[i].length && fake_win_of(mappings[i].va, 1) == w) {
            mmap((void *)(uintptr_t)mappings[i].va, mappings[i].length, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
            mappings[i].length = 0;
            live--;
        }
        fake_wins[w] = fake_wins[--fake_nwins];
        break;
    }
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
        if (!a->count || a->count > LKL_RAMMAP_MAX_SEGS || (a->va & 0xfff)) return -EINVAL;
        {
            uint64_t total_len = 0;
            for (unsigned i = 0; i < a->count; i++) total_len += a->seg[i].len;
            if (fake_win_of(a->va, total_len) < 0) return -ENOENT;   /* no open window holds the range */
        }
        unsigned slot = 0;
        while (slot < map_hwm && mappings[slot].length) slot++;
        if (slot == FAKE_MAPPINGS) return -ENOMEM;
        if (slot == map_hwm) map_hwm++;
        uint64_t at = a->va;
        for (unsigned i = 0; i < a->count; i++) {
            if (!a->seg[i].len || ((a->seg[i].len | a->seg[i].frame_off) & 0xfff) ||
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
        if (atomic_load(&fake_gone)) atomic_fetch_add(&unmap_after_gone, 1);
        if (fail_unmap) { fail_unmap--; return -EIO; }
        {
            const char *path = getenv("GPUD_HOST_FAILUNMAP_FILE");
            if (path && !access(path, F_OK)) return -EIO;
        }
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
