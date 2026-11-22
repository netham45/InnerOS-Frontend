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

int ps5wl_session_rammap_begin(uint64_t guest_ram_bytes);
int ps5wl_session_rammap_finish(bool boot_failed);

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
    fprintf(stderr, "gpud inplace ready pid=%ld guest_ram=%llu\n", (long)getpid(), (unsigned long long)fake_ram);
    while (!stop) usleep(10000);
    result = ps5wl_gpud_stop(5000);
    return result ? 1 : 0;
}
