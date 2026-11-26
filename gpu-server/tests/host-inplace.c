/* gpud host with the PS5 in-place guest backing path, for native tests.
 *
 * Same gpud code as the console (vtest.c built with -DPS5WL_GPUD_INPLACE_TEST),
 * the real compositor RAMMAP adapter and the real RAMMAP library; only the core
 * is faked (compositor/tests/rammap-fake-core.h): guest RAM is the file named
 * on the command line, shared with the test client, so a window written or read
 * by vrend through a borrowed iov is the guest page itself.
 *
 * usage: gpud-host-inplace VTEST_PATH RENDER_PATH GUEST_RAM_FILE
 * Prints "gpud inplace ready" on stderr once ATTACH_RUNS (GET_PARAM 0x10A1) is
 * armed. Host software GL/Vulkan is only the native fixture renderer. */
#define _GNU_SOURCE
#include "ps5wl_gpud.h"
#include "ps5wl_rammap.h"

#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <wlr/util/log.h>

#include "../../compositor/tests/rammap-fake-core.h"

static volatile sig_atomic_t stop;
static void handler(int sig) { (void)sig; stop = 1; }
unsigned barrier_for_test(void) { return barrier; }

void _wlr_log(enum wlr_log_importance importance, const char *fmt, ...)
{
    va_list ap;
    (void)importance;
    va_start(ap, fmt);
    fputs("rammap: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

/* Dumb (2D) scanouts: the runs of guest RAM placed back to back in one range
 * (the PS5 compositor does this with SDK direct-memory views of the donated
 * pages). The window IS the guest file: MAP_SHARED, no copy. */
struct fake_window { void *base; size_t len; };
static int fake_dumb_map(void *opaque, const struct ps5wl_gpud_rammap_run *runs, unsigned n, void **base, void **token)
{
    (void)opaque;
    size_t total = 0;
    for (unsigned i = 0; i < n; i++) total += runs[i].length;
    total = (total + 0x3fff) & ~(size_t)0x3fff;
    /* 16 KiB aligned, like the console's reservations. */
    char *raw = mmap(NULL, total + 0x4000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) return -ENOMEM;
    char *range = (char *)(((uintptr_t)raw + 0x3fff) & ~(uintptr_t)0x3fff);
    if (range > raw) munmap(raw, (size_t)(range - raw));
    if (raw + total + 0x4000 > range + total) munmap(range + total, (size_t)(raw + total + 0x4000 - (range + total)));
    size_t at = 0;
    for (unsigned i = 0; i < n; i++) {
        size_t len = (runs[i].length + 0x3fff) & ~(size_t)0x3fff;
        if (mmap(range + at, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, guest_fd, (off_t)runs[i].offset) == MAP_FAILED) {
            munmap(range, total);
            return -EIO;
        }
        at += len;
    }
    struct fake_window *w = malloc(sizeof(*w));
    if (!w) { munmap(range, total); return -ENOMEM; }
    *w = (struct fake_window){range, total};
    *base = range;
    *token = w;
    return 0;
}
static int fake_dumb_unmap(void *opaque, void *token)
{
    (void)opaque;
    struct fake_window *w = token;
    if (munmap(w->base, w->len)) return -errno;
    free(w);
    return 0;
}
/* GPUD_HOST_ACQUIRE_PROBE=<path>: the compositor's side of a scanout handle, in-process
 * (ps5wl_gpud_scanout_acquire/window/release only exist in-process). A is
 * [handle u64][23 desc words] -> [status i32][window va u64][bytes u64][ticket u32];
 * R is [ticket u32] -> [0]. */
int ps5wl_gpud_test_hold_scanout_lock(unsigned ms);
struct ticket_slot { struct ps5wl_gpud_scanout_ticket *t; };
static struct ticket_slot tickets[16];
static void *acquire_probe(void *path)
{
    int l = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", (const char *)path);
    unlink(sa.sun_path);
    if (l < 0 || bind(l, (struct sockaddr *)&sa, sizeof(sa)) || listen(l, 4)) return NULL;
    for (;;) {
        int c = accept(l, NULL, NULL);
        if (c < 0) continue;
        for (;;) {
            unsigned char op;
            if (recv(c, &op, 1, MSG_WAITALL) != 1) break;
            if (op == 'A') {
                uint64_t handle; uint32_t desc[23];
                if (recv(c, &handle, sizeof(handle), MSG_WAITALL) != sizeof(handle) ||
                    recv(c, desc, sizeof(desc), MSG_WAITALL) != sizeof(desc)) break;
                struct ps5wl_gpud_scanout_ticket *t = NULL;
                int32_t status = ps5wl_gpud_scanout_acquire(handle, desc, 23, &t);
                uint64_t va = 0, bytes = 0; uint32_t slot = 0xffffffffu;
                if (!status) {
                    size_t n = 0;
                    va = (uint64_t)(uintptr_t)ps5wl_gpud_scanout_window(t, &n);
                    bytes = n;
                    for (slot = 0; slot < 16 && tickets[slot].t; slot++) {}
                    if (slot == 16) { ps5wl_gpud_scanout_release(t); status = -1; slot = 0xffffffffu; }
                    else tickets[slot].t = t;
                }
                unsigned char out[4 + 8 + 8 + 4];
                memcpy(out, &status, 4); memcpy(out + 4, &va, 8); memcpy(out + 12, &bytes, 8); memcpy(out + 20, &slot, 4);
                if (send(c, out, sizeof(out), MSG_NOSIGNAL) != sizeof(out)) break;
            } else if (op == 'H') {   /* H [ms u32] -> [status i32]: hold the registry lock for ms, return once held */
                uint32_t ms; int32_t status;
                if (recv(c, &ms, 4, MSG_WAITALL) != 4) break;
                status = ps5wl_gpud_test_hold_scanout_lock(ms);
                if (send(c, &status, 4, MSG_NOSIGNAL) != 4) break;
            } else if (op == 'R') {
                uint32_t slot; int32_t status = -1;
                if (recv(c, &slot, 4, MSG_WAITALL) != 4) break;
                if (slot < 16 && tickets[slot].t) { ps5wl_gpud_scanout_release(tickets[slot].t); tickets[slot].t = NULL; status = 0; }
                if (send(c, &status, 4, MSG_NOSIGNAL) != 4) break;
            } else break;
        }
        close(c);
    }
}
int ps5wl_session_rammap_begin(uint64_t guest_ram_bytes);
int ps5wl_session_rammap_finish(bool boot_failed);
void ps5wl_gpud_test_quiesce_tick(void);

/* The PS5 gpud watchdog runs the RAMMAP quiesce tick once a second; the host build has no watchdog
 * thread, so this one drives the identical function at the same cadence. */
static void *quiesce_tick_thread(void *unused)
{
    (void)unused;
    while (!stop) {
        ps5wl_gpud_test_quiesce_tick();
        for (int i = 0; i < 100 && !stop; i++) usleep(10000);
    }
    return NULL;
}

/* Model of the core's HALT for the quiesce tests (inert unless GPUD_HOST_HALT_RESULT_FILE is set): HALT
 * answers EBUSY until the quiesce barrier is DONE and no window is live; then it succeeds, which is
 * recorded in the result file together with the UNMAP calls that reached the core after it released
 * guest RAM. GPUD_HOST_HALT_REQUEST_FILE / GPUD_HOST_FRAME_GONE_FILE start HALT (see rammap-fake-core.h). */
static void *halt_model_thread(void *path)
{
    char tmp[4096];
    snprintf(tmp, sizeof(tmp), "%s.tmp", (const char *)path);
    while (!stop) {
        fake_core_poll_triggers();
        if ((barrier & LKL_RAMMAP_Q_REQUESTED) && (barrier & LKL_RAMMAP_Q_DONE) && !live) {
            FILE *f = fopen(tmp, "w");
            if (f) {
                fprintf(f, "HALT 0 gone=%d unmap_after_gone=%d done_count=%d live=%d\n", (int)atomic_load(&fake_gone),
                        atomic_load(&unmap_after_gone), done_count, live);
                fclose(f);
                rename(tmp, path);
            }
            return NULL;
        }
        usleep(20000);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    if (argc != 4) { fprintf(stderr, "usage: gpud-host-inplace VTEST_PATH RENDER_PATH GUEST_RAM_FILE\n"); return 2; }
    signal(SIGTERM, handler); signal(SIGINT, handler);
    struct stat st;
    guest_fd = open(argv[3], O_RDWR);
    if (guest_fd < 0 || fstat(guest_fd, &st) || st.st_size <= 0 || (st.st_size & 0x3fff)) {
        fprintf(stderr, "guest RAM file %s unusable\n", argv[3]);
        return 2;
    }
    fake_ram = (uint64_t)st.st_size;
    atomic_store(&frame_ready, true);
    struct ps5wl_gpud_config config = {.vtest_path = argv[1], .render_path = argv[2]};
    int result = ps5wl_gpud_start(&config);
    if (result) { fprintf(stderr, "gpud start: %d\n", result); return 1; }
    result = ps5wl_session_rammap_begin(fake_ram);
    if (!result) result = ps5wl_session_rammap_finish(false);
    if (result) { fprintf(stderr, "rammap arm failed: %d\n", result); return 1; }
    static const struct ps5wl_gpud_dumb_ops dumb = {.map = fake_dumb_map, .unmap = fake_dumb_unmap};
    result = ps5wl_gpud_dumb_enable(&dumb, NULL, fake_ram);
    if (result) { fprintf(stderr, "dumb enable failed: %d\n", result); return 1; }
    if (getenv("GPUD_HOST_ACQUIRE_PROBE")) {
        pthread_t t;
        pthread_create(&t, NULL, acquire_probe, getenv("GPUD_HOST_ACQUIRE_PROBE"));
        pthread_detach(t);
    }
    pthread_t tick;
    pthread_create(&tick, NULL, quiesce_tick_thread, NULL);
    if (getenv("GPUD_HOST_HALT_RESULT_FILE")) {
        pthread_t t;
        pthread_create(&t, NULL, halt_model_thread, getenv("GPUD_HOST_HALT_RESULT_FILE"));
        pthread_detach(t);
    }
    fprintf(stderr, "gpud inplace ready pid=%ld guest_ram=%llu\n", (long)getpid(), (unsigned long long)fake_ram);
    while (!stop) usleep(10000);
    pthread_join(tick, NULL);
    result = ps5wl_gpud_stop(5000);
    fprintf(stderr, "fake core: unmap_after_gone=%d\n", atomic_load(&unmap_after_gone));
    return result ? 1 : 0;
}
