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

#include "rammap-fake-core.h"
static struct ps5wl_gpud_rammap_ops callbacks;
static void *callback_opaque;

void _wlr_log(enum wlr_log_importance importance, const char *fmt, ...) {
    (void)importance; (void)fmt;
}
int ps5wl_gpud_rammap_enable(const struct ps5wl_gpud_rammap_ops *ops,
                            void *opaque, uint64_t bytes) {
    if (!ops || bytes != fake_ram || callbacks.attach) return -EINVAL;
    callbacks = *ops;
    callback_opaque = opaque;
    return 0;
}
int ps5wl_session_rammap_begin(uint64_t guest_ram_bytes);
int ps5wl_session_rammap_finish(bool boot_failed);
unsigned long long ps5wl_session_rammap_reserve(unsigned long long bytes, unsigned long long align);
int main(void) {
    fake_ram = RAM;
    /* g35: windows are page tables the VM map cannot see. Every range handed to
     * the library is RESERVED, 1 GiB aligned: reservations never overlap, and
     * unrelated mmaps made while windows are live (and after UNMAP) never land
     * inside any of them. */
    {
        const unsigned long long gib = 1ull << 30;
        unsigned long long a = ps5wl_session_rammap_reserve(3 * gib, gib), b = ps5wl_session_rammap_reserve(3 * gib, gib);
        CHECK(a && b && !((a | b) & (gib - 1)));
        CHECK(a != b && (b >= a + 3 * gib || a >= b + 3 * gib));
        CHECK(!ps5wl_session_rammap_reserve(0, gib) && !ps5wl_session_rammap_reserve(gib + 0x1000, gib) && !ps5wl_session_rammap_reserve(gib, 3));
        struct { unsigned long long va, len; } held[] = {{a, 3 * gib}, {b, 3 * gib}};
        for (unsigned i = 0; i < 4000; i++) {
            size_t len = 4096u * (1 + (i % 64));
            void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            CHECK(p != MAP_FAILED);
            for (unsigned h = 0; h < 2; h++)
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
          callbacks.query && callbacks.live && callbacks.done);
    const struct ps5wl_gpud_rammap_run runs[] = {
        {.offset = 0x10100, .length = 0x800},
        {.offset = 0x11000, .length = 0x1000},
        {.offset = 0x40000, .length = 0x4000},
    };
    void *addresses[3] = {0}, *token = NULL;
    CHECK(callbacks.attach(callback_opaque, runs, 3, addresses, &token) == 0);
    CHECK(token && live == 1 && callbacks.live(callback_opaque) == 1);
    CHECK((uintptr_t)addresses[0] % 0x1000 == 0x100);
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
    CHECK(callbacks.done(callback_opaque) == 0 && done_count == 1);
    /* The core released guest RAM (lkl_host_mem_release revokes every export, then frees the frame table): QUERY
     * answers ENXIO and a detach/UNMAP could only answer ENOENT. forget drops each window by bookkeeping alone (no ctl
     * call) and released resets the budget, so live() reaches zero and nothing stays "stuck". One window is first
     * left pinned by a failed UNMAP, like a retained token. */
    CHECK(callbacks.forget && callbacks.released);
    void *w1[1] = {0}, *w2[1] = {0}, *w3[1] = {0}, *t1 = NULL, *t2 = NULL, *t3 = NULL;
    const struct ps5wl_gpud_rammap_run r1[] = {{.offset = 0x20000, .length = 0x4000}};
    const struct ps5wl_gpud_rammap_run r2[] = {{.offset = 0x24000, .length = 0x4000}};
    const struct ps5wl_gpud_rammap_run r3[] = {{.offset = 0x28000, .length = 0x4000}};
    CHECK(callbacks.attach(callback_opaque, r1, 1, w1, &t1) == 0 && callbacks.attach(callback_opaque, r2, 1, w2, &t2) == 0 &&
          callbacks.attach(callback_opaque, r3, 1, w3, &t3) == 0 && live == 3 && callbacks.live(callback_opaque) == 3);
    fail_unmap = 1;
    CHECK(callbacks.detach(callback_opaque, t3) == -EIO && callbacks.live(callback_opaque) == 3);
    char gone_path[64];
    snprintf(gone_path, sizeof(gone_path), "/tmp/ps5wl-adapter-gone-%d", (int)getpid());
    setenv("GPUD_HOST_FRAME_GONE_FILE", gone_path, 1);
    CHECK(callbacks.query(callback_opaque, &state) == 0); /* trigger file absent: still a working core */
    FILE *gone = fopen(gone_path, "w");
    CHECK(gone && fclose(gone) == 0);
    CHECK(callbacks.query(callback_opaque, &state) == -ENXIO && !live && atomic_load(&fake_gone));
    CHECK(callbacks.live(callback_opaque) == 3 && atomic_load(&unmap_after_gone) == 0);
    callbacks.forget(callback_opaque, t1);
    callbacks.forget(callback_opaque, t2);
    callbacks.forget(callback_opaque, t3);
    CHECK(atomic_load(&unmap_after_gone) == 0); /* bookkeeping only: no UNMAP reached the core */
    callbacks.released(callback_opaque);
    CHECK(callbacks.live(callback_opaque) == 0 && atomic_load(&unmap_after_gone) == 0);
    CHECK(callbacks.attach(callback_opaque, r1, 1, w1, &t1) != 0 && !t1 && callbacks.live(callback_opaque) == 0);
    unlink(gone_path);
    close(guest_fd);
    puts("PS5 RAMMAP adapter: fail-closed selftest, 3 borrowed iovs, failed-UNMAP pin, HALT quiesce PASS");
    return 0;
}
