/* The real PS5 compositor-to-gpud RAMMAP adapter against fake LKL ctl.
 * The guest memfd is shared between the fake core and the mapped gpud window:
 * writing through the callback's iov MUST alter guest RAM, not staging.
 */
#define _GNU_SOURCE
#define PS5WL_PS5 1
#define PS5WL_SESSION 1
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wlr/util/log.h>

#include "ps5wl_gpud.h"
#include "ps5wl_rammap.h"

#define RAM (64ull << 20)
#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "RAMMAP adapter failed at line %d: %s\n", __LINE__, #condition); \
    return 1; } } while (0)

static int guest_fd, live, fail_map, fail_unmap, arm_count, done_count;
static atomic_bool frame_ready;
static unsigned barrier;
static struct { uint64_t va, length; } mappings[16];
static struct ps5wl_gpud_rammap_ops callbacks;
static void *callback_opaque;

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
void _wlr_log(enum wlr_log_importance importance, const char *fmt, ...) {
    (void)importance; (void)fmt;
}
int ps5wl_gpud_rammap_enable(const struct ps5wl_gpud_rammap_ops *ops,
                            void *opaque, uint64_t bytes) {
    if (!ops || bytes != RAM || callbacks.attach) return -EINVAL;
    callbacks = *ops;
    callback_opaque = opaque;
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
        if (!a->count || a->count > LKL_RAMMAP_MAX_SEGS || (a->va & 0x3fff)) return -EINVAL;
        unsigned slot = 0;
        while (slot < 16 && mappings[slot].length) slot++;
        if (slot == 16) return -ENOMEM;
        uint64_t at = a->va;
        for (unsigned i = 0; i < a->count; i++) {
            if (!a->seg[i].len || ((a->seg[i].len | a->seg[i].frame_off) & 0x3fff) ||
                a->seg[i].frame_off > RAM || a->seg[i].len > RAM - a->seg[i].frame_off)
                return -EINVAL;
            /* Raw-PTE model: the core enters PTEs into the (reserved) range and
             * refuses a present group; the VM entry itself is never replaced. */
            for (unsigned m = 0; m < 16; m++)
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
        for (unsigned i = 0; i < 16; i++) if (mappings[i].length && mappings[i].va == a->va) {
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

int ps5wl_session_rammap_begin(uint64_t guest_ram_bytes);
int ps5wl_session_rammap_finish(bool boot_failed);
unsigned long long ps5wl_session_rammap_pick_va(unsigned long long bytes);
int main(void) {
    /* g35: windows are raw PTEs the VM map cannot see. Every range handed to
     * the library is RESERVED: picks never overlap, and unrelated mmaps made
     * while windows are live (and after UNMAP) never land inside any of them. */
    {
        unsigned long long a = ps5wl_session_rammap_pick_va(32768), b = ps5wl_session_rammap_pick_va(32768),
                           c = ps5wl_session_rammap_pick_va(2ull << 30);
        CHECK(a && b && c && !((a | b | c) & 0x3fff));
        CHECK(a != b && (b >= a + 32768 || a >= b + 32768));
        struct { unsigned long long va, len; } held[] = {{a, 32768}, {b, 32768}, {c, 2ull << 30}};
        for (unsigned i = 0; i < 4000; i++) {
            size_t len = 4096u * (1 + (i % 64));
            void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            CHECK(p != MAP_FAILED);
            for (unsigned h = 0; h < 3; h++)
                CHECK((unsigned long long)(uintptr_t)p + len <= held[h].va || held[h].va + held[h].len <= (unsigned long long)(uintptr_t)p);
            if (i % 3) munmap(p, len); /* keep a third live so the address space churns */
        }
    }
    guest_fd = memfd_create("ps5wl-rammap-test-guest", 0);
    CHECK(guest_fd >= 0 && !ftruncate(guest_fd, RAM));
    /* A BOOT failure while QUERY still returns ENXIO joins its worker
     * promptly, never self-tests partly torn-down guest frames. */
    CHECK(ps5wl_session_rammap_begin(RAM) == 0);
    CHECK(ps5wl_session_rammap_finish(true) == -ECANCELED);
    CHECK(!live && !arm_count && !callbacks.attach);
    /* A fake BOOT call reserves its frame table after the worker has already
     * observed ENXIO, then the core's capability gate waits for the worker. */
    fail_map = 1;
    CHECK(ps5wl_session_rammap_begin(RAM) == 0);
    usleep(100000);
    CHECK(!arm_count && !callbacks.attach);
    atomic_store(&frame_ready, true);
    CHECK(ps5wl_session_rammap_finish(false) == -EIO);
    CHECK(!live && !arm_count && !callbacks.attach);
    atomic_store(&frame_ready, false);
    CHECK(ps5wl_session_rammap_begin(RAM) == 0);
    usleep(100000);
    CHECK(!arm_count && !callbacks.attach);
    atomic_store(&frame_ready, true);
    CHECK(ps5wl_session_rammap_finish(false) == 0);
    CHECK(!live && arm_count == 1 && callbacks.attach && callbacks.detach &&
          callbacks.query && callbacks.reap && callbacks.live && callbacks.done);
    const struct ps5wl_gpud_rammap_run runs[] = {
        {.offset = 0x10100, .length = 0x800},
        {.offset = 0x11000, .length = 0x1000},
        {.offset = 0x40000, .length = 0x4000},
    };
    void *addresses[3] = {0}, *token = NULL;
    CHECK(callbacks.attach(callback_opaque, runs, 3, addresses, &token) == 0);
    CHECK(token && live == 1 && callbacks.live(callback_opaque) == 1);
    CHECK((uintptr_t)addresses[0] % 0x4000 == 0x100);
    /* Unrelated allocations while a window is LIVE must never land on it
     * (its PTEs are invisible to the VM map; only the reservation protects it). */
    for (unsigned i = 0; i < 4000; i++) {
        size_t len = 4096u * (1 + (i % 64));
        char *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        CHECK(p != MAP_FAILED);
        uintptr_t w0 = (uintptr_t)addresses[0] & ~(uintptr_t)0x3fff, w1 = ((uintptr_t)addresses[2] + 0x4000) & ~(uintptr_t)0x3fff;
        CHECK((uintptr_t)p + len <= w0 || w1 <= (uintptr_t)p);
        if (i % 3) munmap(p, len);
    }
    *(uint8_t *)addresses[0] = 0x79;
    *(uint8_t *)addresses[2] = 0xa6;
    uint8_t value = 0;
    CHECK(pread(guest_fd, &value, 1, 0x10100) == 1 && value == 0x79);
    CHECK(pread(guest_fd, &value, 1, 0x40000) == 1 && value == 0xa6);
    fail_unmap = 1;
    CHECK(callbacks.detach(callback_opaque, token) == -EIO);
    CHECK(live == 1 && callbacks.live(callback_opaque) == 1);
    CHECK(callbacks.detach(callback_opaque, token) == 0);
    CHECK(!live && !callbacks.live(callback_opaque));
    unsigned state = 0;
    barrier |= LKL_RAMMAP_Q_REQUESTED;
    CHECK(callbacks.query(callback_opaque, &state) == 0 &&
          (state & LKL_RAMMAP_Q_REQUESTED));
    CHECK(callbacks.reap(callback_opaque) == 0);
    CHECK(callbacks.done(callback_opaque) == 0 && done_count == 1);
    close(guest_fd);
    puts("PS5 RAMMAP adapter: fail-closed selftest, 3 borrowed iovs, failed-UNMAP pin, HALT quiesce PASS");
    return 0;
}
