/* See gpud_egl_gate.h. */
#define _GNU_SOURCE
#include "gpud_egl_gate.h"

#include <assert.h>
#include <dlfcn.h>
#include <stdatomic.h>
#include <time.h>

static _Atomic(int (*)(void)) probe_fn;
static atomic_bool resolved;
static atomic_ullong st_skipped, st_waited, st_waited_ms, st_timed_out;

void gpud_egl_gate_set_probe(int (*probe)(void))
{
    atomic_store(&probe_fn, probe);
    atomic_store(&resolved, probe != NULL);
}

static int (*probe_get(void))(void)
{
    if (!atomic_load_explicit(&resolved, memory_order_acquire)) {
        /* Mesa patch 0109, exported by libEGL; the executable resolves it like the other DSO hooks (dlsym on the global scope). */
        int (*fn)(void) = NULL;
        void *sym = dlsym(RTLD_DEFAULT, "ps5wl_egl_display_busy");
        if (sym) {
            static_assert(sizeof(fn) == sizeof(sym), "function and object pointers differ");
            __builtin_memcpy(&fn, &sym, sizeof(fn));
        }
        atomic_store_explicit(&probe_fn, fn, memory_order_relaxed);
        atomic_store_explicit(&resolved, true, memory_order_release);
    }
    return atomic_load_explicit(&probe_fn, memory_order_relaxed);
}

bool gpud_egl_busy(void)
{
    int (*fn)(void) = probe_get();
    return fn && fn() != 0;
}

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

bool gpud_egl_wait_idle(unsigned max_ms)
{
    if (!gpud_egl_busy())
        return true;
    const uint64_t t0 = mono_ms();
    unsigned slept_us = 50;
    bool idle = false;
    while (!(idle = !gpud_egl_busy()) && mono_ms() - t0 < max_ms) {
        const struct timespec nap = { 0, (long)slept_us * 1000 };
        nanosleep(&nap, NULL);
        if (slept_us < 2000) slept_us *= 2;
    }
    atomic_fetch_add_explicit(&st_waited, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&st_waited_ms, mono_ms() - t0, memory_order_relaxed);
    if (!idle)
        atomic_fetch_add_explicit(&st_timed_out, 1, memory_order_relaxed);
    return idle;
}

void gpud_egl_gate_note_skip(void) { atomic_fetch_add_explicit(&st_skipped, 1, memory_order_relaxed); }

bool gpud_egl_gate_before_lock(bool try_only)
{
    if (try_only) {
        if (!gpud_egl_busy())
            return true;
        gpud_egl_gate_note_skip();
        return false;
    }
    (void)gpud_egl_wait_idle(2000);
    return true;
}

void gpud_egl_gate_stats(struct gpud_egl_gate_stats *out)
{
    out->skipped = atomic_load(&st_skipped);
    out->waited = atomic_load(&st_waited);
    out->waited_ms = atomic_load(&st_waited_ms);
    out->timed_out = atomic_load(&st_timed_out);
}
