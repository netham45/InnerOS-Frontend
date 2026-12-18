/* SPDX-License-Identifier: MIT */
#ifndef PS5_SAMPLER_SIGNAL_H
#define PS5_SAMPLER_SIGNAL_H

/* The Venus PC sampler (gpu-server/core/venus_pc_profile.h) interrupts a ring thread inside a batch with a real-time signal, always on.  A signal that arrives while the
 * thread sleeps in a call that is not restarted (nanosleep, a console ioctl that returns EINTR) ends that call early, and code written for a quiet process may treat
 * that as an error.  So the rule for every blocking call a ring thread can be in:
 *   - the standard waits (pthread mutex and condition variables, poll, read and write on pipes and files, sem_wait in our code) retry or tolerate EINTR, and the sampler
 *     installs its handler with SA_RESTART;
 *   - a sleep takes the whole time through ps5_sleep_full (nanosleep that continues after EINTR);
 *   - a console call that may sleep in the kernel and whose EINTR handling is not ours (sceAgcSuspendPoint sleeps until the GPU reaches the suspend point,
 *     sceAgcDriverSubmitDcb waits for ring space) runs with the signal blocked (ps5_sampler_shield_*); a signal sent meanwhile stays pending and is taken when
 *     the call is over, so the sample lands just after it.
 * Shared by the renderer (gpud) and the Mesa winsys (copied into it by deps/mesa/build.py): the signal number must be one. */

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <time.h>

/* SIGUSR1 is the compositor's HALT, SIGUSR2 its watchdog and SIGRTMAX the LKL bridge kick: the sampler's is SIGRTMIN + this, private to gpud. */
#define PS5_SAMPLER_SIGNAL_OFFSET 8
/* gpud's stall sampler (gpu-server/vtest/gpud_stall_sample.h, built in by default) interrupts a worker or a lock holder that has sat in one request for seconds, without SA_RESTART:
 * exactly the thread that waits in sceAgcDriverSubmitDcb / sceAgcSuspendPoint while the GPU is hung.  Its signal is held off by the same shield. */
#define PS5_STALL_SIGNAL_OFFSET 9

struct ps5_sampler_shield {
   sigset_t previous;
   bool blocked;
};

static inline void ps5_sampler_shield_enter(struct ps5_sampler_shield *shield)
{
   sigset_t set;

   sigemptyset(&set);
   sigaddset(&set, SIGRTMIN + PS5_SAMPLER_SIGNAL_OFFSET);
   sigaddset(&set, SIGRTMIN + PS5_STALL_SIGNAL_OFFSET);
   shield->blocked = pthread_sigmask(SIG_BLOCK, &set, &shield->previous) == 0;
}

/* Back to what the thread had: a signal the thread already had blocked (the Venus one in every thread but the sampled ring threads) stays blocked. */
static inline void ps5_sampler_shield_leave(const struct ps5_sampler_shield *shield)
{
   if (!shield->blocked)
      return;
   sigset_t set;
   bool any = false;

   sigemptyset(&set);
   if (sigismember(&shield->previous, SIGRTMIN + PS5_SAMPLER_SIGNAL_OFFSET) != 1) {
      sigaddset(&set, SIGRTMIN + PS5_SAMPLER_SIGNAL_OFFSET);
      any = true;
   }
   if (sigismember(&shield->previous, SIGRTMIN + PS5_STALL_SIGNAL_OFFSET) != 1) {
      sigaddset(&set, SIGRTMIN + PS5_STALL_SIGNAL_OFFSET);
      any = true;
   }
   if (any)
      pthread_sigmask(SIG_UNBLOCK, &set, NULL);
}

/* nanosleep for the whole time: a signal ends nanosleep early with the time left, which this sleeps out. */
static inline void ps5_sleep_full(const struct timespec *delay)
{
   struct timespec left = *delay;

   while (nanosleep(&left, &left) == -1 && errno == EINTR) {
   }
}

#endif
