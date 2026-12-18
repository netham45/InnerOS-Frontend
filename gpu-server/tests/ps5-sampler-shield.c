/* ps5_sampler_shield_* holds off BOTH gpud samplers' signals (the Venus PC sampler's SIGRTMIN+8 and the stall sampler's SIGRTMIN+9, the latter installed without SA_RESTART like
 * gpud_stall_sample.h does) around a call that sleeps in the kernel: the call is never interrupted, the signals stay pending and are taken after the shield, and a signal the thread
 * had blocked before the shield is still blocked after it.
 *   cc -std=gnu11 -Wall -Wextra -Werror -O1 -pthread -I gpu-server/core -o ps5-sampler-shield gpu-server/tests/ps5-sampler-shield.c && ./ps5-sampler-shield */
#define _GNU_SOURCE 1
#include "ps5_sampler_signal.h"

#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define SIG_VENUS (SIGRTMIN + PS5_SAMPLER_SIGNAL_OFFSET)
#define SIG_STALL (SIGRTMIN + PS5_STALL_SIGNAL_OFFSET)

static _Atomic int handled_venus, handled_stall;
static _Atomic bool in_shield, ring_started, control_on, done;
static int shield_call_rc, bare_call_rc, bare_errno;
static bool blocked_after_a, blocked_after_b;

static void handler(int sig)
{
   if (sig == SIG_VENUS)
      atomic_fetch_add(&handled_venus, 1);
   else
      atomic_fetch_add(&handled_stall, 1);
}

static bool blocked(int sig)
{
   sigset_t now;

   assert(pthread_sigmask(SIG_SETMASK, NULL, &now) == 0);
   return sigismember(&now, sig) == 1;
}

static void *ring(void *unused)
{
   struct timespec delay = { 0, 300 * 1000 * 1000 };
   struct ps5_sampler_shield shield;
   sigset_t set;

   (void)unused;
   /* A: both signals unblocked before the shield (a gpud request worker): the shield holds them off, and unblocks them again. */
   sigemptyset(&set);
   sigaddset(&set, SIG_VENUS);
   sigaddset(&set, SIG_STALL);
   pthread_sigmask(SIG_UNBLOCK, &set, NULL);
   atomic_store(&ring_started, true);
   ps5_sampler_shield_enter(&shield);
   atomic_store(&in_shield, true);
   shield_call_rc = nanosleep(&delay, NULL);           /* the stand-in for sceAgcDriverSubmitDcb: fails on EINTR */
   assert(atomic_load(&handled_venus) == 0 && atomic_load(&handled_stall) == 0);     /* nothing was taken inside the shield */
   atomic_store(&in_shield, false);
   ps5_sampler_shield_leave(&shield);
   /* the pending signals are taken at the unblock: both handlers ran by now */
   assert(atomic_load(&handled_venus) >= 1 && atomic_load(&handled_stall) >= 1);
   blocked_after_a = blocked(SIG_VENUS) || blocked(SIG_STALL);

   /* B: the Venus signal was blocked before (every thread but the sampled ring threads): it stays blocked, the stall signal goes back to unblocked. */
   sigemptyset(&set);
   sigaddset(&set, SIG_VENUS);
   pthread_sigmask(SIG_BLOCK, &set, NULL);
   ps5_sampler_shield_enter(&shield);
   ps5_sampler_shield_leave(&shield);
   blocked_after_b = blocked(SIG_VENUS) && !blocked(SIG_STALL);

   /* control: without the shield the stall signal does end a sleep early, or the storm proves nothing */
   atomic_store(&control_on, true);
   bare_call_rc = nanosleep(&delay, NULL);
   bare_errno = errno;
   atomic_store(&done, true);
   return NULL;
}

int main(void)
{
   struct sigaction action;
   struct timespec nap = { 0, 1000 * 1000 };
   pthread_t thread;
   unsigned sent = 0;

   memset(&action, 0, sizeof(action));
   action.sa_handler = handler;                         /* no SA_RESTART: the stall sampler's own flags */
   sigemptyset(&action.sa_mask);
   assert(sigaction(SIG_VENUS, &action, NULL) == 0 && sigaction(SIG_STALL, &action, NULL) == 0);

   assert(pthread_create(&thread, NULL, ring, NULL) == 0);
   while (!atomic_load(&in_shield))
      nanosleep(&nap, NULL);
   while (atomic_load(&in_shield)) {                    /* the storm: both signals, all through the shielded sleep */
      pthread_kill(thread, SIG_VENUS);
      pthread_kill(thread, SIG_STALL);
      sent += 2;
      nanosleep(&nap, NULL);
   }
   assert(sent >= 20);
   while (!atomic_load(&control_on))
      nanosleep(&nap, NULL);
   while (!atomic_load(&done)) {
      pthread_kill(thread, SIG_STALL);
      nanosleep(&nap, NULL);
   }
   assert(pthread_join(thread, NULL) == 0);

   assert(shield_call_rc == 0);                         /* the shielded call ran its whole time */
   assert(!blocked_after_a);
   assert(blocked_after_b);
   assert(bare_call_rc == -1 && bare_errno == EINTR);   /* control: the unshielded sleep was interrupted */
   printf("ps5-sampler-shield ok (%u signals sent into the shield)\n", sent);
   return 0;
}
