/* SPDX-License-Identifier: MIT */
#include "audio.h"
#include <signal.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <time.h>
#ifdef PS5WL_PS5
#include "ps5log.h"
#include "../backend/ps5/thread_priority.h"
#define audio_log(...) ps5log(__VA_ARGS__)
#else
#define audio_log(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)
#endif

/* PA and its sink own their entire lifetime on these threads. In particular,
 * the Wayland thread never closes a port or frees a live PA object. */
int ps5wl_pulse_run(const atomic_bool *stop);
static struct {
    pthread_t thread;
    atomic_bool stop, done;
    bool started, stopped;
} audio;

static void *audio_thread(void *unused) {
    (void)unused;
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &mask, NULL);
#ifdef PS5WL_PS5
    /* A grain of sound is due every 5.3 ms. At the 700 of gpud and Mesa these
     * threads wait behind a loading game's. The sink takes over this one's. */
    ps5_rt_thread_priority("sound");
#endif
    int rc = ps5wl_pulse_run(&audio.stop);
    audio_log("audio: embedded PulseAudio exited rc=%d", rc);
    atomic_store_explicit(&audio.done, true, memory_order_release);
    return NULL;
}

int ps5wl_audio_start(void) {
    /* Once per process, including after a shutdown deadline. */
    if (audio.started) return 0;
    atomic_store(&audio.stop, false);
    atomic_store(&audio.done, false);
    int rc = pthread_create(&audio.thread, NULL, audio_thread, NULL);
    if (rc) return -1;
    audio.started = true;
    return 0;
}

/* The session thread and the wlroots thread both stop it (the second finds it stopped). */
static pthread_mutex_t audio_stop_mu = PTHREAD_MUTEX_INITIALIZER;
static void audio_stop_locked(void);
void ps5wl_audio_stop(void) {
    pthread_mutex_lock(&audio_stop_mu);
    audio_stop_locked();
    pthread_mutex_unlock(&audio_stop_mu);
}

static void audio_stop_locked(void) {
    if (!audio.started || audio.stopped) return;
    atomic_store_explicit(&audio.stop, true, memory_order_release);
    for (unsigned i = 0; i < 50 && !atomic_load_explicit(&audio.done, memory_order_acquire); i++) {
        struct timespec delay = {.tv_nsec = 10000000};
        nanosleep(&delay, NULL);
    }
    if (atomic_load_explicit(&audio.done, memory_order_acquire)) pthread_join(audio.thread, NULL);
    else {
        /* An unresponsive platform call cannot hold Wayland teardown hostage.
         * Leave all worker-owned state alive until it exits or LoadExec. */
        pthread_detach(audio.thread);
        audio_log("audio: embedded PulseAudio shutdown deadline; continuing teardown");
    }
    audio.stopped = true;
}
