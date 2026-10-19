/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Actual production sink/core with a scripted blocking AudioOut ABI.
 * This proves thread ownership and deadlines, not console kernel behaviour. */
#include <config.h>
#include "audio.h"
#include <assert.h>
#include <ltdl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <pulse/mainloop.h>
#include <pulse/timeval.h>
#include <pulsecore/core.h>
#include <pulsecore/cpu.h>
#include <pulsecore/module.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static bool in_output, release_output, blocked;
static atomic_bool worker_done;
static unsigned opens, outputs, closes;
static pthread_t owner;
int ps5_register_modules(void);

int sceAudioOutInit(void) { owner = pthread_self(); return 0; }
int sceAudioOutOpen(int user, int type, int index, uint32_t grain, uint32_t rate, uint32_t format) {
    assert(user == 0xff && type == 0 && index == 0 && grain == 256 && rate == 48000 && format == 1);
    assert(pthread_equal(owner, pthread_self()));
    opens++;
    return 1;
}
int sceAudioOutSetVolume(int port, int flags, const int32_t *volume) {
    assert(port == 1 && flags == 3 && volume[0] == 0x8000);
    assert(pthread_equal(owner, pthread_self()));
    return 0;
}
int sceAudioOutOutput(int port, const void *samples) {
    assert(port == 1 && samples && pthread_equal(owner, pthread_self()));
    pthread_mutex_lock(&lock);
    in_output = true;
    outputs++;
    pthread_cond_signal(&changed);
    while (blocked && !release_output) pthread_cond_wait(&changed, &lock);
    pthread_mutex_unlock(&lock);
    struct timespec delay = {.tv_nsec = 40000000};
    nanosleep(&delay, NULL);
    pthread_mutex_lock(&lock);
    in_output = false;
    pthread_mutex_unlock(&lock);
    return 256;
}
int sceAudioOutClose(int port) {
    assert(port == 1 && pthread_equal(owner, pthread_self()));
    pthread_mutex_lock(&lock);
    assert(!in_output);
    closes++;
    pthread_mutex_unlock(&lock);
    return 0;
}

static void check_stop(pa_mainloop_api *api, pa_time_event *event,
                       const struct timeval *now, void *userdata) {
    const atomic_bool *stop = userdata;
    if (atomic_load(stop)) api->quit(api, 0);
    else {
        struct timeval next = *now;
        pa_timeval_add(&next, 10000);
        api->time_restart(event, &next);
    }
}
/* Isolate the sink under test; the compositor test covers real embedded.c. */
int ps5wl_pulse_run(const atomic_bool *stop) {
    assert(lt_dlinit() == 0 && ps5_register_modules() == 0);
    pa_mainloop *loop = pa_mainloop_new();
    pa_mainloop_api *api = pa_mainloop_get_api(loop);
    pa_core *core = pa_core_new(api, true, false, 0);
    assert(core);
    core->state = PA_CORE_RUNNING;
    core->exit_idle_time = -1;
    pa_cpu_init(&core->cpu_info);
    pa_module *module;
    assert(pa_module_load(&module, core, "module-ps5-sink", "") == 0);
    struct timeval now;
    pa_gettimeofday(&now);
    pa_time_event *timer = api->time_new(api, &now, check_stop, (void *)stop);
    int rc = 0;
    pa_mainloop_run(loop, &rc);
    api->time_free(timer);
    pa_module_unload_all(core);
    pa_core_unref(core);
    pa_mainloop_free(loop);
    lt_dlexit();
    atomic_store_explicit(&worker_done, true, memory_order_release);
    return rc;
}
static double seconds(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
int main(int argc, char **argv) {
    (void)argv;
    blocked = argc > 1;
    double start = seconds();
    assert(ps5wl_audio_start() == 0);
    assert(seconds() - start < .1);
    pthread_mutex_lock(&lock);
    while (!in_output) pthread_cond_wait(&changed, &lock);
    pthread_mutex_unlock(&lock);
    start = seconds();
    ps5wl_audio_stop();
    double elapsed = seconds() - start;
    assert(elapsed < .75);
    if (blocked) {
        assert(elapsed >= .45);
        pthread_mutex_lock(&lock);
        assert(closes == 0 && in_output);
        release_output = true;
        pthread_cond_signal(&changed);
        pthread_mutex_unlock(&lock);
        for (unsigned i = 0; i < 200 && !atomic_load_explicit(&worker_done, memory_order_acquire); i++) {
            struct timespec delay = {.tv_nsec = 10000000};
            nanosleep(&delay, NULL);
        }
    }
    assert(atomic_load_explicit(&worker_done, memory_order_acquire));
    assert(opens == 1 && outputs >= 1 && closes == 1);
    /* Stop is idempotent and cannot join/detach an already reaped worker. */
    ps5wl_audio_stop();
    printf("PASS production direct sink: blocked=%d opens=%u outputs=%u closes=%u stop=%.3fs; same-thread Close\n",
           blocked, opens, outputs, closes, elapsed);
    return 0;
}
