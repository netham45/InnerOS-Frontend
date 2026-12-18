/* Host test of gpu-server/core/gpud_egl_gate.c: the retirement proof path with a held EGL display mutex.
 *   cc -std=gnu11 -Wall -Wextra -Werror -Igpu-server/core -o build/gpud-egl-gate gpu-server/tests/gpud-egl-gate.c gpu-server/core/gpud_egl_gate.c -ldl -pthread
 *
 * The model: `display` is Mesa's display mutex, `users` is what Mesa patch 0109 counts (threads waiting for or holding it), `registry` is virgl_lock.
 * A thread H sits inside an EGL call (display held 600 ms: a driver call waiting for pages).  The bind of ctx0 is eglMakeCurrent, i.e. a lock of
 * `display`.  enter() is virgl_enter: gate, lock the registry, bind.  Without the gate the proof thread parks inside the bind with the registry held and
 * every other registry user waits for H; with it the proof thread skips the turn and a request that must bind waits off the registry. */
#include "gpud_egl_gate.h"

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t display = PTHREAD_MUTEX_INITIALIZER, registry = PTHREAD_MUTEX_INITIALIZER;
static atomic_int users;
static atomic_int h_inside;

static int mock_busy(void) { return atomic_load(&users) != 0; }

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

/* An EGL call: counted while it waits for and holds the display mutex (_eglLockDisplay .. _eglUnlockDisplay). */
static void egl_call(unsigned hold_ms)
{
    atomic_fetch_add(&users, 1);
    pthread_mutex_lock(&display);
    if (hold_ms) usleep(hold_ms * 1000u);
    pthread_mutex_unlock(&display);
    atomic_fetch_sub(&users, 1);
}

static void *holder(void *arg)
{
    atomic_store(&h_inside, 1);
    egl_call((unsigned)(uintptr_t)arg);
    atomic_store(&h_inside, 0);
    return NULL;
}

/* virgl_enter(try_only, bind_ctx0): the gate (when `gated`), the registry lock, the bind under it. */
static bool enter(bool try_only, bool gated)
{
    if (gated && !gpud_egl_gate_before_lock(try_only))
        return false;
    if (try_only) {
        if (pthread_mutex_trylock(&registry))
            return false;
    } else {
        pthread_mutex_lock(&registry);
    }
    egl_call(0);   /* force_ctx_0 -> eglMakeCurrent */
    return true;
}

static void leave(void) { pthread_mutex_unlock(&registry); }

static atomic_int proof_done, guest_done, request_done;
static atomic_int gated_mode;
static double guest_wait_ms, proof_ms, request_ms;

static void *proof_thread(void *unused)
{
    (void)unused;
    const double t0 = now_ms();
    if (enter(true, atomic_load(&gated_mode))) leave();
    proof_ms = now_ms() - t0;
    atomic_store(&proof_done, 1);
    return NULL;
}

/* A guest-lane user: needs the registry, no ctx0 bind (virgl_begin_guest). */
static void *guest_thread(void *unused)
{
    (void)unused;
    const double t0 = now_ms();
    pthread_mutex_lock(&registry);
    guest_wait_ms = now_ms() - t0;
    pthread_mutex_unlock(&registry);
    atomic_store(&guest_done, 1);
    return NULL;
}

/* A request that must bind ctx0 (virgl_begin). */
static void *request_thread(void *unused)
{
    (void)unused;
    const double t0 = now_ms();
    enter(false, atomic_load(&gated_mode));
    leave();
    request_ms = now_ms() - t0;
    atomic_store(&request_done, 1);
    return NULL;
}

static void run_scenario(bool gated)
{
    atomic_store(&gated_mode, gated);
    atomic_store(&proof_done, 0);
    atomic_store(&guest_done, 0);
    atomic_store(&request_done, 0);
    pthread_t h, p, g, r;
    pthread_create(&h, NULL, holder, (void *)(uintptr_t)600);
    while (!atomic_load(&h_inside)) usleep(100);
    usleep(20000);                       /* H is inside the driver with the display mutex */
    const double t0 = now_ms();
    pthread_create(&p, NULL, proof_thread, NULL);
    usleep(30000);
    pthread_create(&g, NULL, guest_thread, NULL);
    pthread_create(&r, NULL, request_thread, NULL);
    pthread_join(g, NULL);
    const double guest_done_ms = now_ms() - t0;
    pthread_join(p, NULL);
    pthread_join(r, NULL);
    pthread_join(h, NULL);
    printf("%s: proof thread returned after %.0f ms, guest-lane user got the registry after %.0f ms (done %.0f ms), bind request finished after %.0f ms\n",
           gated ? "gated  " : "ungated", proof_ms, guest_wait_ms, guest_done_ms, request_ms);
    if (!gated) {
        assert(guest_wait_ms > 400.0);   /* the defect: everyone waits behind the proof thread's bind */
    } else {
        assert(proof_ms < 100.0);        /* skipped, not parked */
        assert(guest_wait_ms < 50.0);    /* the registry was never held across the wait */
        assert(request_ms > 300.0 && request_ms < 1500.0);   /* the request that must bind waited for the display, off the registry */
    }
}

int main(void)
{
    /* No probe symbol (a Mesa without 0109, this host): idle, nothing changes. */
    gpud_egl_gate_set_probe(NULL);
    assert(!gpud_egl_busy() && gpud_egl_wait_idle(1000) && gpud_egl_gate_before_lock(true) && gpud_egl_gate_before_lock(false));
    puts("PASS no probe symbol: the gate is transparent");

    gpud_egl_gate_set_probe(mock_busy);
    assert(!gpud_egl_busy());
    atomic_store(&users, 1);
    assert(gpud_egl_busy() && !gpud_egl_gate_before_lock(true));          /* an optional worker skips while the display is busy */
    struct gpud_egl_gate_stats s;
    gpud_egl_gate_stats(&s);
    assert(s.skipped == 1);
    const double t0 = now_ms();
    assert(!gpud_egl_wait_idle(80));                                       /* bounded: still busy after 80 ms */
    assert(now_ms() - t0 >= 75.0 && now_ms() - t0 < 400.0);
    gpud_egl_gate_stats(&s);
    assert(s.waited == 1 && s.timed_out == 1);
    atomic_store(&users, 0);
    assert(gpud_egl_wait_idle(80) && gpud_egl_gate_before_lock(true));
    puts("PASS probe: skip while busy, bounded wait, idle again");

    run_scenario(false);
    run_scenario(true);
    puts("PASS proof path with a held display mutex: the registry stays free for everyone else");
    return 0;
}
