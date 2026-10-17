/* SPDX-License-Identifier: MIT */
#include <config.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <unistd.h>
#include <pulse/simple.h>
#include <pulse/error.h>
#include <pulsecore/log.h>
#include "../daemon/ps5log.h"

static void deadline(int sig) {
    (void)sig;
    static const char line[] = "EXIT 124 native-client watchdog\n";
    ps5log_emergency_write(line, sizeof(line) - 1);
    _exit(124);
}
int main(void) {
    ps5log_init("ps5wl-pacat", 9640);
    signal(SIGALRM, deadline);
    alarm(30);
    /* context.c logs "Negotiated SHM" and "Negotiated SHM type" at DEBUG.
     * Keep these exact protocol verdicts, rather than inferring from AF_UNIX. */
    pa_log_set_level(PA_LOG_DEBUG);
    pa_sample_spec spec = {PA_SAMPLE_S16LE, 48000, 2};
    int error = 0;
    pa_simple *stream = pa_simple_new("unix:/system_tmp/pulse/native", "ps5wl-pacat", PA_STREAM_PLAYBACK,
        NULL, "native 660Hz tone", &spec, NULL, NULL, &error);
    if (!stream) {
        ps5log("connect failed: %s", pa_strerror(error));
        ps5log("EXIT 1"); ps5log_flush_wait(2000); return 1;
    }
    int16_t samples[512];
    int result = 0;
    ps5log("native unix playback START 660Hz, ten seconds; verify SHM verdict above");
    for (unsigned frame = 0; frame < 480000; frame += 256) {
        for (unsigned i = 0; i < 256; i++)
            samples[i * 2] = samples[i * 2 + 1] = (int16_t)(4096 * sin(2 * 3.141592653589793 * 660 * (frame + i) / 48000));
        if (pa_simple_write(stream, samples, sizeof(samples), &error) < 0) { result = 1; break; }
    }
    if (!result && pa_simple_drain(stream, &error) < 0) result = 1;
    ps5log("native unix playback END result=%d error=%s", result, result ? pa_strerror(error) : "none");
    pa_simple_free(stream);
    alarm(0);
    ps5log("EXIT %d", result);
    ps5log_flush_wait(2000);
    return result;
}
