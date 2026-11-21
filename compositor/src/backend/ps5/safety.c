/* Best-effort userspace containment; no handler can recover a kernel deadlock. */
#define _XOPEN_SOURCE 700
#include "safety_phase.h"
#include "ps5.h"
#include "ps5log.h"
#if defined(PS5WL_SESSION) && PS5WL_SESSION
#include "../../session_ops.h"
#endif
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <time.h>
#include <ucontext.h>
#include <ps5/kernel.h>
#include <unistd.h>
_Static_assert(ATOMIC_INT_LOCK_FREE == 2 && ATOMIC_LONG_LOCK_FREE == 2,
 "watchdog and fatal handlers require lock-free atomics");
static _Atomic int video = -1;
static _Atomic long heartbeat, deadline, grace_until;
static atomic_bool armed;
static atomic_bool foreground_owned;
static _Atomic int startup_state;
static _Atomic long boot_begin_ms, last_guest_printk_ms;
static atomic_bool boot_inflight;
static _Atomic int boot_abort_state; /* 0 idle, 1 HALT running, 2 HALT finished */
static unsigned char signal_stacks[4][65536];
static struct wl_event_source *heartbeat_timer;
static long milliseconds(void) {
 struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
 return now.tv_sec * 1000L + now.tv_nsec / 1000000L;
}
static int close_video(void) {
 int handle = atomic_exchange_explicit(&video, -1, memory_order_relaxed);
 return handle >= 0 ? sceVideoOutClose(handle) : 0;
}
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
#if PS5WL_TEST_SECONDS > 0
 ps5_fault_capture(mc, sig);
#endif
 close_video(); ps5_process_exit(128 + sig);
}
int ps5_safety_thread_stack(unsigned slot) {
 if (slot >= 4) return -1;
 stack_t stack = { .ss_sp = signal_stacks[slot], .ss_size = sizeof(signal_stacks[slot]) };
 return sigaltstack(&stack, NULL);
}
static void *watchdog(void *unused) {
 (void)unused; ps5_safety_thread_stack(2);
 for (;;) {
  struct timespec pause = { .tv_nsec = 100000000 }; nanosleep(&pause, NULL);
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
  int stalled = now - atomic_load_explicit(&heartbeat, memory_order_relaxed) > 3000;
  if (!stalled && (!end || now < end)) continue;
  if (ps5wl_safety_defer_exit(&startup_state)) {
   static const char pending[] =
    "ps5wl WATCHDOG startup deadline/stall: closing VideoOut; deferring exit until BOOT worker returns\n";
   ps5log_emergency_write(pending, sizeof(pending)-1);
   close_video();
   atomic_store_explicit(&armed, false, memory_order_release);
   continue;
  }
  static const char stall[] = "ps5wl WATCHDOG main-loop heartbeat stalled >3s; closing VideoOut\n";
  static const char limit[] = "ps5wl WATCHDOG phase/validation hard deadline; closing VideoOut\n";
  ps5log_emergency_write(stalled ? stall : limit, stalled ? sizeof(stall)-1 : sizeof(limit)-1);
  close_video(); ps5_process_exit(stalled ? 124 : 0);
 }
}
static int tick(void *data) {
 atomic_store_explicit(&heartbeat, milliseconds(), memory_order_relaxed);
 (void)data; wl_event_source_timer_update(heartbeat_timer, 100); return 0;
}
int ps5_safety_init(struct wl_event_loop *loop) {
 if (ps5_safety_thread_stack(0)) return -1;
#if PS5WL_TEST_SECONDS > 0
 if (ps5_fault_init()) return -1;
#endif
 extern const unsigned char __image_start[];
 ps5log("native image base=%p fatal_handler=%p", __image_start, fatal_signal);
 intptr_t kernel_base = kernel_dynlib_mapbase_addr(-1, 1);
 if (!kernel_base) kernel_base = kernel_dynlib_mapbase_addr(-1, 0x2001);
 ps5log("native module bases kernel=%p libc=%p",
  (void *)kernel_base,
  (void *)kernel_dynlib_mapbase_addr(-1, 2));
 struct sigaction action = { .sa_sigaction = fatal_signal, .sa_flags = SA_SIGINFO | SA_ONSTACK };
 sigemptyset(&action.sa_mask);
 const int signals[] = { SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGFPE, SIGSYS, SIGPIPE };
 for (unsigned i = 0; i < sizeof(signals)/sizeof(signals[0]); ++i)
  if (sigaction(signals[i], &action, NULL)) return -1;
 ps5log("fatal handlers installed SEGV BUS ILL ABRT FPE SYS PIPE; native mcontext offset=64");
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
