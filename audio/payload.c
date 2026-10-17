/* SPDX-License-Identifier: MIT */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <stdint.h>
#include <machine/ucontext.h>
#include "ps5log.h"
int pa_ps5_daemon_main(int argc, char **argv);

static int make_dir(const char *path) {
    return mkdir(path, 0700) == 0 || errno == EEXIST ? 0 : -1;
}
static int make_identity(void) {
    const char *path = "/data/ps5wl/pulse/machine-id";
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return errno == EEXIST ? 0 : -1;
    /* Use PA's own entropy source for persistent host identity. Clients and
     * the server read the same file, without relying on a console hostname. */
    extern void pa_random_seed(void);
    extern void pa_random(void *, size_t);
    unsigned char id[16];
    char text[33];
    static const char hex[] = "0123456789abcdef";
    pa_random_seed();
    pa_random(id, sizeof(id));
    for (unsigned i = 0; i < sizeof(id); ++i) {
        text[2*i] = hex[id[i] >> 4]; text[2*i+1] = hex[id[i] & 15];
    }
    text[32] = '\n';
    size_t offset = 0;
    while (offset < sizeof(text)) {
        ssize_t count = write(fd, text + offset, sizeof(text) - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) { close(fd); unlink(path); return -1; }
        offset += (size_t)count;
    }
    return close(fd);
}
#if defined(PS5WL_PULSE_TEST_SECONDS) && PS5WL_PULSE_TEST_SECONDS > 0
/* Diagnostic ABI reused from probes/lkl/faults.c and PS5 safety.c: the
 * firmware's machine context follows a measured opaque 64-byte prefix. */
static void fatal_signal(int signal, siginfo_t *info, void *context) {
    const mcontext_t *mc = &((const struct {
        unsigned char prefix[64]; mcontext_t machine;
    } *)context)->machine;
    static const char hex[] = "0123456789abcdef";
    char text[256]; size_t n = 0;
    const char *labels[] = {"FATAL signal=", " address=", " rip=", " image="};
    extern const unsigned char __image_start[];
    const uintptr_t values[] = {(uintptr_t)signal, (uintptr_t)info->si_addr,
        mc->mc_rip, (uintptr_t)__image_start};
    for (unsigned i = 0; i < 4; ++i) {
        for (const char *p = labels[i]; *p; ++p) text[n++] = *p;
        for (int shift = 60; shift >= 0; shift -= 4) text[n++] = hex[(values[i] >> shift) & 15];
    }
    text[n++] = '\n';
    const char exit_label[] = "EXIT ";
    for (unsigned i = 0; i < sizeof(exit_label)-1; ++i) text[n++] = exit_label[i];
    int code = 128 + signal;
    text[n++] = '0' + code / 100; text[n++] = '0' + code / 10 % 10;
    text[n++] = '0' + code % 10; text[n++] = '\n';
    ps5log_emergency_write(text, n);
    _exit(code);
}
void ps5wl_pulse_faults(void) {
    struct sigaction action = {.sa_sigaction = fatal_signal, .sa_flags = SA_SIGINFO | SA_RESETHAND};
    sigemptyset(&action.sa_mask);
    const int signals[] = {SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGFPE, SIGSYS};
    for (unsigned i = 0; i < sizeof(signals)/sizeof(signals[0]); ++i)
        sigaction(signals[i], &action, NULL);
}
static void *watchdog(void *unused) {
    (void)unused;
    struct timespec delay = {.tv_sec = PS5WL_PULSE_TEST_SECONDS};
    while (nanosleep(&delay, &delay) < 0 && errno == EINTR) {}
    ps5log("bounded daemon deadline; requesting graceful SIGTERM");
    kill(getpid(), SIGTERM);
    delay = (struct timespec){.tv_sec = 3};
    while (nanosleep(&delay, &delay) < 0 && errno == EINTR) {}
    static const char line[] = "EXIT 124 daemon watchdog\n";
    ps5log_emergency_write(line, sizeof(line) - 1);
    _exit(124);
    return NULL;
}
#endif
int main(void) {
    ps5log_init("ps5wl-pulse", 9639);
    /* Optional bounded acceptance build; production exits by native PA EXIT. */
#if defined(PS5WL_PULSE_TEST_SECONDS) && PS5WL_PULSE_TEST_SECONDS > 0
    pthread_t timer;
    if (pthread_create(&timer, NULL, watchdog, NULL) != 0) {
        ps5log("EXIT 1 watchdog creation failed");
        return 1;
    }
    pthread_detach(timer);
#endif
    if (make_dir("/data/ps5wl") || make_dir("/data/ps5wl/pulse") || make_dir("/system_tmp/pulse") || make_identity()) {
        ps5log("directory creation failed errno=%d", errno);
        ps5log("EXIT 1");
        ps5log_flush_wait(2000);
        return 1;
    }
    char *argv[] = {"ps5wl-pulse", NULL};
    ps5log("PulseAudio 17.0 foreground daemon; TCP :4713 and unix /system_tmp/pulse/native");
#if defined(PS5WL_PULSE_TEST_SECONDS) && PS5WL_PULSE_TEST_SECONDS > 0
    /* Attach the bounded diagnostic observer before early PA assertions. */
    ps5log_flush_wait(2000);
#endif
    int rc = pa_ps5_daemon_main(1, argv);
    ps5log("EXIT %d", rc);
    ps5log_flush_wait(2000);
    return rc;
}
