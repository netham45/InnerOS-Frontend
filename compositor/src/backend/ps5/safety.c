/* Best-effort userspace containment; no handler can recover a kernel deadlock. */
#define _XOPEN_SOURCE 700
#include "safety_phase.h"
#include "../../thread_hb.h"
#include "display_pipe.h"
#include "ps5.h"
#include "ps5log.h"
#if defined(PS5WL_SESSION) && PS5WL_SESSION
#include "../../session_ops.h"
#endif
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <time.h>
#include <ucontext.h>
#include <ps5/kernel.h>
#include <unistd.h>
#include <sys/thr.h>
_Static_assert(ATOMIC_INT_LOCK_FREE == 2 && ATOMIC_LONG_LOCK_FREE == 2 &&
 ATOMIC_POINTER_LOCK_FREE == 2,
 "watchdog and fatal handlers require lock-free atomics");
/* The frontend beacon (src/fe_beacon.c) is in the compositor executable only; the standalone oracles that link this file have none. */
extern void ps5wl_fe_beacon_tick(long now_ms, long heartbeat_ms) __attribute__((weak));
static _Atomic int video = -1;
static _Atomic long heartbeat, deadline, grace_until;
static atomic_bool armed;
static atomic_bool foreground_owned;
static _Atomic int startup_state;
static _Atomic long boot_begin_ms, last_guest_printk_ms;
static atomic_bool boot_inflight;
static _Atomic int boot_abort_state; /* 0 idle, 1 HALT running, 2 HALT finished */
static unsigned char signal_stacks[10][65536];
static struct wl_event_source *heartbeat_timer;
static pthread_t main_thread;
static long main_tid; /* the main thread's kernel thread id: the fatal handler signals it with thr_kill, which takes no libthr lock */
/* Only the main event-loop thread writes these. The sequence brackets the
 * pair so a watchdog sample never combines a new name with an old timestamp.
 * A stalled writer between stores is reported as a transition, not as a
 * stale callback. No pointer refers to a temporary or mutable string. */
static _Atomic unsigned marker_sequence;
static const char * _Atomic marker_phase;
static _Atomic long marker_entered_ms;
static long milliseconds(void) {
 struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
 return now.tv_sec * 1000L + now.tv_nsec / 1000000L;
}
static void marker_publish(const char *phase, long entered_ms) {
 atomic_fetch_add_explicit(&marker_sequence, 1, memory_order_acq_rel);
 atomic_store_explicit(&marker_entered_ms, entered_ms, memory_order_relaxed);
 atomic_store_explicit(&marker_phase, phase, memory_order_relaxed);
 atomic_fetch_add_explicit(&marker_sequence, 1, memory_order_release);
}
struct ps5_safety_marker ps5_safety_marker_enter(const char *phase) {
 struct ps5_safety_marker previous = {
  atomic_load_explicit(&marker_phase, memory_order_relaxed),
  atomic_load_explicit(&marker_entered_ms, memory_order_relaxed)
 };
 marker_publish(phase, milliseconds());
 PDISP_CB_ENTER(phase);
 return previous;
}
void ps5_safety_marker_leave(struct ps5_safety_marker previous) {
 PDISP_CB_LEAVE();
 marker_publish(previous.phase, previous.entered_ms);
}
static char *marker_text(char *out, const char *text, unsigned max) {
 while (max-- && *text) *out++ = *text++;
 return out;
}
static char *marker_number(char *out, unsigned long number) {
 char reverse[3 * sizeof(number)];
 unsigned count = 0;
 do { reverse[count++] = '0' + number % 10; number /= 10; } while (number);
 while (count) *out++ = reverse[--count];
 return out;
}
static void marker_warn(long now, long heartbeat_ms) {
 const char *phase = "unmarked";
 long entered_ms = 0;
 bool coherent = false;
 for (unsigned attempt = 0; attempt < 3; ++attempt) {
  unsigned before = atomic_load_explicit(&marker_sequence, memory_order_acquire);
  if (before & 1) continue;
  const char *name = atomic_load_explicit(&marker_phase, memory_order_relaxed);
  long entered = atomic_load_explicit(&marker_entered_ms, memory_order_relaxed);
  unsigned after = atomic_load_explicit(&marker_sequence, memory_order_acquire);
  if (before != after) continue;
  phase = name ? name : "unmarked";
  entered_ms = entered;
  coherent = true;
  break;
 }
 /* If the writer stopped between stores, no coherent phase/age exists. */
 if (!coherent) phase = "transition";
 char text[192], *at = text;
 at = marker_text(at, "ps5wl WATCHDOG heartbeat>1s phase=", 192);
 at = marker_text(at, phase, 48);
 at = marker_text(at, " phase_age_ms=", 192);
 if (coherent)
  at = marker_number(at, entered_ms > 0 && now >= entered_ms ?
   (unsigned long)(now - entered_ms) : 0);
 else
  at = marker_text(at, "unknown", 192);
 at = marker_text(at, " phase_entered_ms=", 192);
 if (coherent && entered_ms > 0)
  at = marker_number(at, (unsigned long)entered_ms);
 else
  at = marker_text(at, "unknown", 192);
 at = marker_text(at, " heartbeat_age_ms=", 192);
 at = marker_number(at, now >= heartbeat_ms ?
  (unsigned long)(now - heartbeat_ms) : 0);
 *at++ = '\n';
 ps5log_emergency_write(text, (size_t)(at - text));
}
/* The watchdog sends SIGUSR2 directly to the registered event-loop pthread.
 * This diagnostic handler must not allocate, resolve symbols, or take a lock. */
static char *signal_text(char *out, const char *text) {
 while (*text) *out++ = *text++;
 return out;
}
static char *signal_hex(char *out, uintptr_t value) {
 static const char digits[] = "0123456789abcdef";
 for (int shift = (int)(sizeof(value) * 8) - 4; shift >= 0; shift -= 4)
  *out++ = digits[(value >> shift) & 15];
 return out;
}
/* What the handler below saw of the stuck main thread: its pc and, for a thread blocked in _umtx_op, the wait object (rdi) and operation (rsi).
 * The watchdog thread reads them once the stall is seconds old and hands them to gpud's stall sampler, which follows the mutex to its owner. */
static _Atomic uintptr_t main_sample_rip, main_sample_rdi, main_sample_rsi;
static _Atomic unsigned main_sample_seq;
extern void ps5wl_gpud_stall_main_waiter(uintptr_t rip, uintptr_t rdi, uintptr_t rsi) __attribute__((weak));
/* Heap accounting at a stall point (common/census/ps5wl_heap_account.c): census atomics and log lines only, no allocator call on this thread. */
extern void ps5wl_heap_account_stall(const char *why) __attribute__((weak));
static void main_stack_signal(int sig, siginfo_t *info, void *context) {
 (void)sig; (void)info;
 char text[384], *at = signal_text(text, "ps5wl WATCHDOG interrupted main thread");
 /* Firmware-measured native signal-context prefix; same layout as fatal_signal. */
 const mcontext_t *mc = &((const struct {
  unsigned char native_prefix[64]; mcontext_t machine;
 } *)context)->machine;
 if (mc->mc_len >= 256 && mc->mc_len <= 2048) {
  uintptr_t rip = (uintptr_t)mc->mc_rip, rsp = (uintptr_t)mc->mc_rsp;
  uintptr_t frame = (uintptr_t)mc->mc_rbp;
  at = signal_hex(signal_text(at, " rip=0x"), rip);
  at = signal_hex(signal_text(at, " rsp=0x"), rsp);
  at = signal_hex(signal_text(at, " rbp=0x"), frame);
  at = signal_hex(signal_text(at, " rdi=0x"), (uintptr_t)mc->mc_rdi);
  at = signal_hex(signal_text(at, " rsi=0x"), (uintptr_t)mc->mc_rsi);
  at = signal_hex(signal_text(at, " rdx=0x"), (uintptr_t)mc->mc_rdx);
  atomic_store_explicit(&main_sample_rip, rip, memory_order_relaxed);
  atomic_store_explicit(&main_sample_rdi, (uintptr_t)mc->mc_rdi, memory_order_relaxed);
  atomic_store_explicit(&main_sample_rsi, (uintptr_t)mc->mc_rsi, memory_order_relaxed);
  atomic_fetch_add_explicit(&main_sample_seq, 1, memory_order_release);
  /* Never follow a saved frame outside the interrupted RSP's 16-KiB page. */
  uintptr_t page_end = (rsp & ~(uintptr_t)0x3fff) + 0x4000;
  for (unsigned depth = 0; depth < 6 && page_end >= 16; ++depth) {
   if ((frame & 7) || frame < rsp || frame > page_end - 16) break;
   const uintptr_t *fp = (const uintptr_t *)frame;
   uintptr_t next = fp[0], pc = fp[1];
   at = signal_text(at, " frame");
   *at++ = '0' + depth;
   at = signal_hex(signal_text(at, "=0x"), pc);
   if (next <= frame) break;
   frame = next;
  }
 } else {
  at = signal_text(at, " invalid native mcontext");
 }
 *at++ = '\n';
 ps5log_emergency_write(text, (size_t)(at - text));
}
static int close_video(void) {
 int handle = atomic_exchange_explicit(&video, -1, memory_order_relaxed);
 return handle >= 0 ? sceVideoOutClose(handle) : 0;
}
extern int ps5wl_census_pc_module(uintptr_t pc, const char **name, uintptr_t *offset) __attribute__((weak));
/* gpud's stall sampler (vtest.c): one line per registered gpud thread with its _umtx_op wait object. Async-signal-safe; absent without gpud. */
extern void ps5wl_gpud_fatal_waits(void (*emit)(const char *, size_t), int (*module_of)(uintptr_t, const char **, uintptr_t *)) __attribute__((weak));
static void fatal_signal(int sig, siginfo_t *info, void *context) {
 char text[704]; size_t n = 0;
 const char prefix[] = "ps5wl FATAL signal=0x";
 for (size_t i = 0; i < sizeof(prefix) - 1; ++i) text[n++] = prefix[i];
 static const char digits[] = "0123456789abcdef";
 text[n++] = digits[(sig >> 4) & 15]; text[n++] = digits[sig & 15];
 const char middle[] = " address=0x";
 for (size_t i = 0; i < sizeof(middle) - 1; ++i) text[n++] = middle[i];
 uintptr_t address = (uintptr_t)info->si_addr;
 for (int shift = 60; shift >= 0; shift -= 4) text[n++] = digits[(address >> shift) & 15];
 const char code_label[] = " code=0x";
 for (size_t i = 0; i < sizeof(code_label) - 1; ++i) text[n++] = code_label[i];
 for (int shift = 28; shift >= 0; shift -= 4)
  text[n++] = digits[((unsigned)info->si_code >> shift) & 15];
 /* Firmware-measured prefix, also used by the Vulkan fault collector. */
 const mcontext_t *mc = &((const struct {
  unsigned char native_prefix[64]; mcontext_t machine;
 } *)context)->machine;
 if (mc->mc_len >= 256 && mc->mc_len <= 2048) {
  const char *labels[] = { " rip=0x", " rsp=0x", " rbp=0x", " rax=0x", " rdi=0x", " rsi=0x" };
  const uintptr_t values[] = { mc->mc_rip, mc->mc_rsp, mc->mc_rbp,
   mc->mc_rax, mc->mc_rdi, mc->mc_rsi };
  for (size_t r = 0; r < sizeof(values) / sizeof(values[0]); ++r) {
   for (const char *label = labels[r]; *label; ++label) text[n++] = *label;
   for (int shift = 60; shift >= 0; shift -= 4)
    text[n++] = digits[(values[r] >> shift) & 15];
  }
  /* Follow only the interrupted stack's current 16-KiB page: a corrupt
   * saved frame must not send this fatal handler into a guard page. */
  uintptr_t frame = (uintptr_t)mc->mc_rbp;
  uintptr_t rsp = (uintptr_t)mc->mc_rsp;
  uintptr_t page_end = (rsp & ~(uintptr_t)0x3fff) + 0x4000;
  for (unsigned depth = 0; depth < 6; depth++) {
   if ((frame & 7) || frame < rsp || frame > page_end - 16) break;
   const uintptr_t *fp = (const uintptr_t *)frame;
   uintptr_t next = fp[0], pc = fp[1];
   const char frame_label[] = " frame0=0x";
   for (size_t i = 0; i < sizeof(frame_label) - 1; ++i)
    text[n++] = frame_label[i] == '0' ? digits[depth] : frame_label[i];
   for (int shift = 60; shift >= 0; shift -= 4)
    text[n++] = digits[(pc >> shift) & 15];
   if (next <= frame) break;
   frame = next;
  }
 }
 text[n++] = '\n'; ps5log_emergency_write(text, n);
 /* Where it died: rip and the frame-pointer chain as module+offset (the census module table: the executable and every Mesa DSO, whose load addresses move
  * from run to run and were not in the log).  The chain goes up to 64 KiB above rsp, further than the register line above dares to; this line is written
  * on its own, so a fault on a garbage frame loses only itself. */
 if (mc->mc_len >= 256 && mc->mc_len <= 2048 && ps5wl_census_pc_module) {
  char where[1100], *at = signal_text(where, "ps5wl FATAL where");
  uintptr_t pcs[14]; unsigned np = 0;
  pcs[np++] = (uintptr_t)mc->mc_rip;
  uintptr_t chain = (uintptr_t)mc->mc_rbp, sp = (uintptr_t)mc->mc_rsp;
  while (np < 14 && !(chain & 7) && chain >= sp && chain <= sp + 0x10000) {
   const uintptr_t *fp = (const uintptr_t *)chain;
   const uintptr_t next = fp[0];
   pcs[np++] = fp[1];
   if (next <= chain) break;
   chain = next;
  }
  for (unsigned k = 0; k < np; k++) {
   const char *module = NULL; uintptr_t offset = 0;
   at = signal_text(at, k ? " pc" : " rip");
   if (k) *at++ = (char)('0' + (k < 10 ? k : k - 10)), *at++ = '=';
   else *at++ = '=';
   if (ps5wl_census_pc_module(pcs[k], &module, &offset)) {
    for (unsigned i = 0; module[i] && i < 40; i++) *at++ = module[i];
    at = signal_hex(signal_text(at, "+0x"), offset);
   } else {
    at = signal_hex(signal_text(at, "0x"), pcs[k]);
   }
  }
  *at++ = '\n';
  ps5log_emergency_write(where, (size_t)(at - where));
 }
 /* What every thread was waiting on when this one died: a word the crash corrupted (a umutex whose owner word a late locker overwrote) is paired with the
  * threads blocked on its address.  The main thread is interrupted with its watchdog signal (its handler writes the registers it saw: rdi/rsi/rdx are the
  * _umtx_op wait object, operation and value), the gpud threads by gpud's sampler; thr_kill and nanosleep are async-signal-safe and take no lock. */
 {
  long self = 0;
  if (main_tid && !thr_self(&self) && self != main_tid && !thr_kill(main_tid, SIGUSR2)) {
   struct timespec nap = { .tv_nsec = 30000000 };
   nanosleep(&nap, NULL);
  }
  if (ps5wl_gpud_fatal_waits)
   ps5wl_gpud_fatal_waits(ps5log_emergency_write, ps5wl_census_pc_module);
 }
#if PS5WL_TEST_SECONDS > 0
 ps5_fault_capture(mc, sig);
#endif
 close_video(); ps5_process_exit(128 + sig);
}
int ps5_safety_thread_stack(unsigned slot) {
 if (slot >= 10) return -1;    /* 0 main, 1 flip, 2 watchdog, 3 fault, 4 input reader, 5 render wait, 6 sysevent, 7 session, 8 display, 9 import service */
 stack_t stack = { .ss_sp = signal_stacks[slot], .ss_size = sizeof(signal_stacks[slot]) };
 return sigaltstack(&stack, NULL);
}
static void *watchdog(void *unused) {
 (void)unused; ps5_safety_thread_stack(2);
 long warned_heartbeat = 0;
 bool warned = false;
 struct ps5wl_stall_track stall_track = {0};
 unsigned sample_seq_at_kill = 0;
 long owner_report_ms = 0;
 long heap_report_ms = 0;
 for (;;) {
#if PS5WL_PF
  ps5pf_thread_cpu_tick("comp-watchdog");
#endif
  struct timespec pause = { .tv_nsec = 100000000 }; nanosleep(&pause, NULL);
  /* FB1: the frontend beacon is independent of every other thread, and runs while the watchdog is not armed yet. */
  if (ps5wl_fe_beacon_tick)
   ps5wl_fe_beacon_tick(milliseconds(), atomic_load_explicit(&heartbeat, memory_order_relaxed));
  /* Every other thread's heartbeat (thread_hb.h): scanned here whether or not the watchdog is armed and whether or not a grace period mutes the wlroots-thread check
   * below, so a stuck display, session, input, import, render-wait or flip thread names itself (and its phase) instead of showing up as a silent freeze. */
  {
   struct ps5_hb_report reports[8];
   const long scan_ms = milliseconds();
   const unsigned reported = ps5_hb_scan((uint64_t)scan_ms, reports, 8);
   for (unsigned i = 0; i < reported; i++)
    ps5log("ps5wl WATCHDOG thread=%s %s ms=%llu%s%s", reports[i].name,
     reports[i].event == PS5_HB_STALL_BEGIN ? "stalled" : reports[i].event == PS5_HB_STALL_ONGOING ? "still stalled" : "recovered after stall",
     (unsigned long long)reports[i].ms, reports[i].phase[0] ? " phase=" : "", reports[i].phase);
   static long threads_line_ms;
   if (scan_ms - threads_line_ms >= 15000) {
    char line[400];
    threads_line_ms = scan_ms;
    if (ps5_hb_format(line, sizeof(line), (uint64_t)scan_ms)) ps5log("%s", line);
   }
  }
  if (!atomic_load_explicit(&armed, memory_order_relaxed) &&
      !atomic_load_explicit(&boot_inflight, memory_order_acquire)) continue;
  long now = milliseconds();
#if defined(PS5WL_SESSION) && PS5WL_SESSION
  if (atomic_load_explicit(&boot_inflight, memory_order_acquire) &&
      ps5wl_safety_boot_abort_due(
          now, atomic_load_explicit(&boot_begin_ms, memory_order_relaxed),
          atomic_load_explicit(&last_guest_printk_ms, memory_order_relaxed))) {
   int idle = 0;
   if (atomic_compare_exchange_strong_explicit(&boot_abort_state, &idle, 1,
                                               memory_order_acq_rel, memory_order_acquire)) {
    if (ps5wl_safety_defer_exit(&startup_state)) {
     static const char abort_msg[] =
      "ps5wl WATCHDOG BOOT age 900s / printk silence 180s: closing VideoOut, HALT before exit\n";
     ps5log_emergency_write(abort_msg, sizeof(abort_msg)-1);
     close_video();
     atomic_store_explicit(&armed, false, memory_order_release);
     ps5wl_session_pre_halt_capture();
     for (unsigned tries = 0;; tries++) {
      int rc = ps5wl_session_halt_boot_once();
      if (rc == 0) {
       static const char done[] = "ps5wl WATCHDOG BOOT HALT complete; normal session teardown may proceed\n";
       ps5log_emergency_write(done, sizeof(done)-1);
       break;
      }
      if (tries % 10 == 0)
       ps5log("ps5wl WATCHDOG BOOT HALT rc=%d; retaining donor, retrying", rc);
      nanosleep(&pause, NULL);
     }
    }
    atomic_store_explicit(&boot_abort_state, 2, memory_order_release);
   }
   continue;
  }
#endif
  if (!atomic_load_explicit(&armed, memory_order_relaxed)) continue;
  long end = atomic_load_explicit(&deadline, memory_order_relaxed);
  if (now < atomic_load_explicit(&grace_until, memory_order_relaxed)) continue;
  long heartbeat_ms = atomic_load_explicit(&heartbeat, memory_order_relaxed);
  if (heartbeat_ms != warned_heartbeat) warned = false;
  if (!warned && now - heartbeat_ms > 1000) {
   sample_seq_at_kill = atomic_load_explicit(&main_sample_seq, memory_order_acquire);
   int signal_rc = pthread_kill(main_thread, SIGUSR2);
   if (signal_rc) {
    char failure[96], *at = signal_text(failure, "ps5wl WATCHDOG main thread signal failed rc=0x");
    at = signal_hex(at, (uintptr_t)(unsigned)signal_rc);
    *at++ = '\n';
    ps5log_emergency_write(failure, (size_t)(at - failure));
   }
   marker_warn(now, heartbeat_ms);
   warned_heartbeat = heartbeat_ms;
   warned = true;
  }
  /* A stalled main loop is reported, never fatal (see safety_phase.h). */
  long stall_ms = 0;
  const enum ps5wl_stall_event stall_step = ps5wl_safety_stall_step(&stall_track, now, heartbeat_ms, &stall_ms);
  switch (stall_step) {
  case PS5WL_STALL_BEGIN: case PS5WL_STALL_ONGOING: {
   char line[128], *at = signal_text(line, "ps5wl WATCHDOG main-loop heartbeat stalled ms=");
   at = marker_number(at, (unsigned long)stall_ms);
   at = signal_text(at, " : not exiting, not closing VideoOut\n");
   ps5log_emergency_write(line, (size_t)(at - line));
   marker_warn(now, heartbeat_ms);
   /* Stuck for 5 s: the owner of the mutex the main thread waits on, from the registers the handler recorded at the first second (no further signal to the
    * main thread).  gpud samples that one owner thread; once per 10 s while the stall lasts. */
   if (stall_ms >= 5000 && now - owner_report_ms >= 10000 && ps5wl_gpud_stall_main_waiter &&
       atomic_load_explicit(&main_sample_seq, memory_order_acquire) != sample_seq_at_kill) {
    owner_report_ms = now;
    ps5wl_gpud_stall_main_waiter(atomic_load_explicit(&main_sample_rip, memory_order_relaxed),
     atomic_load_explicit(&main_sample_rdi, memory_order_relaxed), atomic_load_explicit(&main_sample_rsi, memory_order_relaxed));
   }
   /* The heap at the stall, by owner/thread/module/site: at its start and every 10 s after (the allocator is the usual suspect: nothing here calls it). */
   if (ps5wl_heap_account_stall && (stall_step == PS5WL_STALL_BEGIN || now - heap_report_ms >= 10000)) {
    heap_report_ms = now;
    ps5wl_heap_account_stall("main-loop stall");
   }
   /* T2: the main loop's own stall opens a deep capture (once per stall; the session rate-limits it). A detached capture thread, never this one. */
   if (stall_step == PS5WL_STALL_BEGIN) {
#if defined(PS5WL_SESSION) && PS5WL_SESSION
    ps5wl_session_deep_request(PS5WL_DEEP_T2_MAIN_STALL, "main-loop-heartbeat-stalled");
#endif
   }
   break; }
  case PS5WL_STALL_RECOVERED: {
   char line[96], *at = signal_text(line, "ps5wl WATCHDOG main loop recovered after stall ms=");
   at = marker_number(at, (unsigned long)stall_ms);
   *at++ = '\n';
   ps5log_emergency_write(line, (size_t)(at - line));
   break; }
  default: break;
  }
  if (!end || now < end) continue;
  if (ps5wl_safety_defer_exit(&startup_state)) {
   static const char pending[] =
    "ps5wl WATCHDOG startup deadline: closing VideoOut; deferring exit until BOOT worker returns\n";
   ps5log_emergency_write(pending, sizeof(pending)-1);
   close_video();
   atomic_store_explicit(&armed, false, memory_order_release);
   continue;
  }
  /* The one-second marker may predate a callback transition. Snapshot the
   * exact main-loop phase once more at the point of the fatal decision. */
  static const char limit[] = "ps5wl WATCHDOG phase/validation hard deadline; closing VideoOut\n";
  ps5log_emergency_write(limit, sizeof(limit)-1);
  close_video(); ps5_process_exit(0);
 }
}
static int tick(void *data) {
 PS5_SAFETY_MARK_CALLBACK("watchdog_heartbeat_tick");
 atomic_store_explicit(&heartbeat, milliseconds(), memory_order_relaxed);
 (void)data; wl_event_source_timer_update(heartbeat_timer, 100); return 0;
}
int ps5_safety_init(struct wl_event_loop *loop) {
 if (ps5_safety_thread_stack(0)) return -1;
 main_thread = pthread_self();
 { long id = 0; main_tid = thr_self(&id) ? 0 : id; }
 /* Respect a preexisting SIGUSR2 consumer rather than silently replacing it. */
 struct sigaction old_stack_action;
 if (sigaction(SIGUSR2, NULL, &old_stack_action) ||
     old_stack_action.sa_handler != SIG_DFL) {
  ps5log("watchdog main-stack SIGUSR2 unavailable: existing signal consumer");
  errno = EBUSY;
  return -1;
 }
 sigset_t blocked_signals;
 if (pthread_sigmask(SIG_SETMASK, NULL, &blocked_signals) ||
     sigismember(&blocked_signals, SIGUSR2) != 0) {
  ps5log("watchdog main-stack SIGUSR2 blocked on main pthread");
  errno = EBUSY;
  return -1;
 }
#if PS5WL_TEST_SECONDS > 0
 if (ps5_fault_init()) return -1;
#endif
 extern const unsigned char __image_start[];
 ps5log("native image base=%p fatal_handler=%p", __image_start, fatal_signal);
 ps5log("watchdog main-stack signal=SIGUSR2 main_thread=%p handler=%p image_base=%p",
  (void *)(uintptr_t)main_thread, main_stack_signal, __image_start);
 intptr_t kernel_base = kernel_dynlib_mapbase_addr(-1, 1);
 if (!kernel_base) kernel_base = kernel_dynlib_mapbase_addr(-1, 0x2001);
 ps5log("native module bases kernel=%p libc=%p",
  (void *)kernel_base,
  (void *)kernel_dynlib_mapbase_addr(-1, 2));
 Dl_info sdk_module = {0};
 int sdk_mapped = dladdr((void *)sceVideoOutSubmitFlip, &sdk_module);
 ps5log("watchdog module SceVideoOut symbol=%p base=%p path=%s",
  (void *)sceVideoOutSubmitFlip, sdk_mapped ? sdk_module.dli_fbase : NULL,
  sdk_mapped && sdk_module.dli_fname ? sdk_module.dli_fname : "(unavailable)");
 sdk_module = (Dl_info){0};
 sdk_mapped = dladdr((void *)sceMouseRead, &sdk_module);
 ps5log("watchdog module SceMouse symbol=%p base=%p path=%s",
  (void *)sceMouseRead, sdk_mapped ? sdk_module.dli_fbase : NULL,
  sdk_mapped && sdk_module.dli_fname ? sdk_module.dli_fname : "(unavailable)");
 struct sigaction action = { .sa_sigaction = fatal_signal, .sa_flags = SA_SIGINFO | SA_ONSTACK };
 sigemptyset(&action.sa_mask);
 const int signals[] = { SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGFPE, SIGSYS, SIGPIPE };
 for (unsigned i = 0; i < sizeof(signals)/sizeof(signals[0]); ++i)
  if (sigaction(signals[i], &action, NULL)) return -1;
 ps5log("fatal handlers installed SEGV BUS ILL ABRT FPE SYS PIPE; native mcontext offset=64");
 struct sigaction stack_action = { .sa_sigaction = main_stack_signal,
  .sa_flags = SA_SIGINFO | SA_ONSTACK };
 sigemptyset(&stack_action.sa_mask);
 if (sigaction(SIGUSR2, &stack_action, NULL)) return -1;
 /* PS5's dladdr can fail on custom-loaded DSOs; the symbol address is still
  * useful when matched against a fatal RIP and the bundled Gallium ELF. */
 void *dri_screen = dlsym(RTLD_DEFAULT, "driCreateNewScreen3");
 Dl_info dri_module = {0};
 int dri_mapped = dri_screen != NULL && dladdr(dri_screen, &dri_module);
 ps5log("native GL DRI screen=%p dladdr=%d module=%s base=%p thread=%p stack=%p",
  dri_screen, dri_mapped,
  dri_mapped && dri_module.dli_fname ? dri_module.dli_fname : "(unavailable)",
  dri_mapped ? dri_module.dli_fbase : NULL,
  (void *)(uintptr_t)pthread_self(), (void *)&dri_screen);
 /* This Gallium query's default case returns -1 without reading either
  * pointer. It is on the SAME 16 KiB RX page as driCreateNewScreen3 (+0x3f90).
  * Execute it before the first donation or BOOT to identify loader faults. */
 void *gl_probe = dlsym(RTLD_DEFAULT, "dri_query_renderer_string");
 ps5log("native GL execute pre-BOOT begin entry=%p thread=%p",
  gl_probe, (void *)(uintptr_t)pthread_self());
 if (!gl_probe) {
  const char *gl_error = dlerror();
  ps5log("native GL execute pre-BOOT unavailable: %s",
   gl_error ? gl_error : "(no loader error)");
  return -1;
 }
 int (*query_renderer_string)(void *, int, const char **) = gl_probe;
 int gl_result = query_renderer_string(NULL, -1, NULL);
 ps5log("native GL execute pre-BOOT end rc=%d expected=-1", gl_result);
 if (gl_result != -1) return -1;
 heartbeat_timer = wl_event_loop_add_timer(loop, tick, NULL);
 if (!heartbeat_timer) return -1;
 atomic_store(&heartbeat, milliseconds());
 pthread_t thread;
 if (pthread_create(&thread, NULL, watchdog, NULL)) return -1;
 pthread_detach(thread); wl_event_source_timer_update(heartbeat_timer, 100);
 return 0;
}
void ps5_safety_grace(unsigned timeout_ms) {
 long end = milliseconds() + timeout_ms;
 atomic_store(&grace_until, end);
 atomic_store(&deadline, end);
 atomic_store(&armed, true);
}
long ps5_safety_phase_begin(unsigned timeout_ms) {
 long normal_deadline = atomic_load_explicit(&deadline, memory_order_relaxed);
 long now = milliseconds();
 atomic_store_explicit(&startup_state, PS5WL_STARTUP_ACTIVE, memory_order_release);
 atomic_store_explicit(&boot_abort_state, 0, memory_order_release);
 long end = ps5wl_safety_phase_until(now, timeout_ms, normal_deadline);
 /* Attach/donate/boot run on a worker while the event loop heartbeats.
  * Bound cold startup without masking the independent three-second
  * main-loop stall watchdog: grace is only for synchronous pre-loop work. */
 atomic_store_explicit(&heartbeat, now, memory_order_relaxed);
 atomic_store_explicit(&grace_until, 0, memory_order_relaxed);
 atomic_store_explicit(&deadline, end, memory_order_relaxed);
 return normal_deadline;
}
void ps5_safety_wait_boot_halt(void) {
 while (atomic_load_explicit(&boot_abort_state, memory_order_acquire) == 1) {
  const struct timespec pause = { .tv_nsec = 100000000 };
  nanosleep(&pause, NULL); /* never detach or release donation while HALT is pending */
 }
}
bool ps5_safety_phase_end(long normal_deadline) {
 /* The worker has completed: a deferred watchdog can now request the
  * compositor's normal session teardown instead of killing the process. */
 ps5_safety_wait_boot_halt();
 bool deferred = atomic_exchange_explicit(&startup_state, PS5WL_STARTUP_IDLE,
                                           memory_order_acq_rel) == PS5WL_STARTUP_DEFERRED;
 atomic_store_explicit(&heartbeat, milliseconds(), memory_order_relaxed);
 atomic_store_explicit(&deadline, normal_deadline, memory_order_relaxed);
 atomic_store_explicit(&grace_until, 0, memory_order_relaxed);
 return deferred;
}
void ps5_safety_boot_begin(void) {
 long now = milliseconds();
 atomic_store_explicit(&boot_begin_ms, now, memory_order_relaxed);
 atomic_store_explicit(&last_guest_printk_ms, now, memory_order_relaxed);
 atomic_store_explicit(&boot_inflight, true, memory_order_release);
}
void ps5_safety_boot_end(void) {
 atomic_store_explicit(&boot_inflight, false, memory_order_release);
}
void ps5_safety_guest_printk(void) {
 if (atomic_load_explicit(&boot_inflight, memory_order_acquire))
  atomic_store_explicit(&last_guest_printk_ms, milliseconds(), memory_order_relaxed);
}
void ps5_safety_video(int handle) {
 atomic_store(&heartbeat, milliseconds());
 atomic_store(&deadline, PS5WL_TEST_SECONDS > 0 ?
  milliseconds() + (PS5WL_TEST_SECONDS + 3) * 1000L : 0);
 atomic_store(&grace_until, 0);
 atomic_store(&video, handle); atomic_store(&armed, true);
}
int ps5_safety_close(void) { return close_video(); }
void ps5_safety_identify(void) {
 struct ps5_app_info app = {0};
 int big = sceSystemServiceGetAppIdOfRunningBigApp();
 atomic_store(&foreground_owned, sceKernelGetAppInfo(getpid(), &app) == 0 &&
  big > 0 && app.app_id == (uint32_t)big);
}
_Noreturn void ps5_process_exit(int status) {
 char terminal[16] = "EXIT ", digits[10]; size_t n = 5, count = 0;
 unsigned value = status < 0 ? 255 : (unsigned)status;
 do { digits[count++] = '0' + value % 10; value /= 10; } while (value);
 while (count) terminal[n++] = digits[--count];
 terminal[n++] = '\n';
 ps5log_emergency_write(terminal, n);
 if (atomic_load_explicit(&foreground_owned, memory_order_relaxed)) {
  /* Shipping SDL src/main/ps5/SDL_ps5_main.c exits a BigApp through this
   * lifecycle request, not raw process _exit. Best effort in fatal context. */
  int rc = sceSystemServiceLoadExec("exit", NULL);
  char result[] = "ps5wl SystemServiceLoadExec(exit) rc=0x00000000\n";
  size_t at = sizeof("ps5wl SystemServiceLoadExec(exit) rc=0x") - 1;
  for (unsigned i = 0; i < 8; ++i) result[at + i] = "0123456789abcdef"[((unsigned)rc >> (28 - 4 * i)) & 15];
  ps5log_emergency_write(result, sizeof(result) - 1);
  static const char returned[] = "ps5wl SystemServiceLoadExec(exit) returned; awaiting app-manager termination (no raw BigApp exit)\n";
  ps5log_emergency_write(returned, sizeof(returned) - 1);
  /* Raw exit raises SIGSYS in a native title (PS5_RetroArch main.cpp).
   * Never execute it while the application-manager exit is pending. */
  for (;;) pause();
 }
 _exit(status);
}
