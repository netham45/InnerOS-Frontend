/* The Venus PC sampler's wait detection (venus_pc_profile.h): a sampled thread asleep in _umtx_op on one object for a second is reported once per 5 s, with the object
 * and the operation, so that gpud can read the owner out of a libthr mutex (vtest.c ps5wl_gpud_stall_ring_waiter).
 *  1. The decision (venus_pc_wait_note) over sample sequences: the second's worth of consecutive samples on the same object, the five-second rate, a sample that is not a
 *     wait or is on another object restarting the count, the five operations that sleep and no other.
 *  2. The handler records the syscall arguments of the interrupted thread (rdi, rsi): a thread spinning with known values in them is sampled through the real signal. */
#define _GNU_SOURCE 1
#include "venus_metrics.h"

#include <assert.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void ps5log(const char *format, ...)
{
    (void)format;
}

uint64_t venus_mono_ns(void)
{
    struct timespec now;
    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + now.tv_nsec;
}

#include "venus_pc_profile.h"

#define MS UINT64_C(1000000)

static void test_decision(void)
{
    struct venus_pc_wait w = {0};
    const uintptr_t obj = 0x7fff1000, other = 0x7fff2000;
    uint64_t t = 5000 * MS;

    /* a thread that sleeps on one mutex: the first sample starts the count, the one a second later reports */
    assert(!venus_pc_wait_note(&w, true, obj, 5, t));
    assert(!venus_pc_wait_note(&w, true, obj, 5, t + 400 * MS));
    assert(!venus_pc_wait_note(&w, true, obj, 5, t + 999 * MS));
    assert(venus_pc_wait_note(&w, true, obj, 5, t + 1000 * MS));
    /* reported: not again for 5 s, however many samples */
    for (uint64_t at = 1100; at < 6000; at += 100)
        assert(!venus_pc_wait_note(&w, true, obj, 5, t + at * MS));
    assert(venus_pc_wait_note(&w, true, obj, 5, t + 6000 * MS));

    /* another object restarts the count */
    memset(&w, 0, sizeof(w));
    assert(!venus_pc_wait_note(&w, true, obj, 5, t));
    assert(!venus_pc_wait_note(&w, true, other, 5, t + 900 * MS));
    assert(!venus_pc_wait_note(&w, true, other, 5, t + 1500 * MS));   /* 600 ms on `other` */
    assert(venus_pc_wait_note(&w, true, other, 5, t + 1900 * MS));

    /* a sample that is not a wait (running, another syscall, a leaf outside libkernel) ends it */
    memset(&w, 0, sizeof(w));
    assert(!venus_pc_wait_note(&w, true, obj, 5, t));
    assert(!venus_pc_wait_note(&w, false, obj, 5, t + 600 * MS));
    assert(!venus_pc_wait_note(&w, true, obj, 5, t + 700 * MS));
    assert(!venus_pc_wait_note(&w, true, obj, 5, t + 1500 * MS));      /* only 800 ms since the restart */
    assert(!venus_pc_wait_note(&w, true, obj, 3, t + 1600 * MS));      /* UMTX_OP_WAKE is not a sleep */
    assert(!venus_pc_wait_note(&w, true, obj, 5, t + 1700 * MS));
    assert(!venus_pc_wait_note(&w, true, 0, 5, t + 3000 * MS));        /* no object */
    assert(!venus_pc_wait_note(&w, true, obj, 5, t + 3100 * MS));
    assert(venus_pc_wait_note(&w, true, obj, 5, t + 4100 * MS));

    /* the operations a thread sleeps in */
    for (uintptr_t op = 0; op < 40; op++) {
        memset(&w, 0, sizeof(w));
        venus_pc_wait_note(&w, true, obj, op, t);
        const bool sleeps = venus_pc_wait_note(&w, true, obj, op, t + 1500 * MS);
        assert(sleeps == (op == 2 || op == 5 || op == 11 || op == 15 || op == 17));
    }
}

/* A thread that holds known values in rdi and rsi until told to stop; the sampling signal captures them. */
static volatile char stop_spin;
static _Atomic bool spin_ready;

static void *spinner(void *arg)
{
    struct venus_pc_target *t = arg;
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, pc_signal);
    assert(pthread_sigmask(SIG_UNBLOCK, &mask, NULL) == 0);
    atomic_store_explicit(&pc_self, t, memory_order_relaxed);
    atomic_store_explicit(&spin_ready, true, memory_order_release);
    __asm__ volatile("1: pause\n"
                     "cmpb $0, (%2)\n"
                     "je 1b\n"
                     : : "D"((uintptr_t)0x123456789a0), "S"((uintptr_t)5), "r"(&stop_spin) : "memory", "cc");
    atomic_store_explicit(&pc_self, NULL, memory_order_relaxed);
    return NULL;
}

static void test_handler_registers(void)
{
    struct venus_pc_target t = { .in_batch = true };
    pthread_t thread;
    assert(pthread_create(&thread, NULL, spinner, &t) == 0);
    while (!atomic_load_explicit(&spin_ready, memory_order_acquire)) usleep(1000);
    unsigned good = 0;
    for (unsigned i = 0; i < 20 && !good; i++) {
        atomic_store_explicit(&t.state, VENUS_PC_ARMED, memory_order_release);
        assert(pthread_kill(thread, pc_signal) == 0);
        for (unsigned w = 0; w < 200 && atomic_load_explicit(&t.state, memory_order_acquire) != VENUS_PC_READY; w++) usleep(1000);
        assert(atomic_load_explicit(&t.state, memory_order_acquire) == VENUS_PC_READY);
        good = t.rdi == 0x123456789a0 && t.rsi == 5;
        atomic_store_explicit(&t.state, VENUS_PC_IDLE, memory_order_relaxed);
    }
    stop_spin = 1;
    assert(pthread_join(thread, NULL) == 0);
    assert(good);
    /* a thread outside a batch is sampled for nothing, and no register of it is kept */
    struct venus_pc_target idle = { .in_batch = false };
    stop_spin = 0;
    atomic_store_explicit(&spin_ready, false, memory_order_relaxed);
    assert(pthread_create(&thread, NULL, spinner, &idle) == 0);
    while (!atomic_load_explicit(&spin_ready, memory_order_acquire)) usleep(1000);
    atomic_store_explicit(&idle.state, VENUS_PC_ARMED, memory_order_release);
    assert(pthread_kill(thread, pc_signal) == 0);
    for (unsigned w = 0; w < 200 && atomic_load_explicit(&idle.state, memory_order_acquire) != VENUS_PC_READY; w++) usleep(1000);
    assert(atomic_load_explicit(&idle.state, memory_order_acquire) == VENUS_PC_READY && idle.rdi == 0 && idle.rsi == 0 && idle.pc[0] == 0);
    stop_spin = 1;
    assert(pthread_join(thread, NULL) == 0);
}

int main(void)
{
    test_decision();

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    sigaddset(&mask, SIGUSR2);
    sigaddset(&mask, SIGRTMIN + VENUS_PC_SIGNAL_OFFSET);
    assert(pthread_sigmask(SIG_BLOCK, &mask, NULL) == 0);
    venus_pc_start(1);                       /* installs the handler; no ring registers, so the sampler thread has nothing to signal */
    assert(pc_started);
    test_handler_registers();
    venus_pc_stop();
    puts("Venus PC wait: one second asleep on one object reports once per 5 s; the handler keeps rdi and rsi");
    return 0;
}
