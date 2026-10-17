/* Diagnostic collector adapted from clients/vkcube/runtime.c. Signal-frame
 * layout: probes/lkl/faults.c (firmware10.60), mcontext at native context+64.
 * Privileged memory reads run outside the faulting thread; never stdio there. */
#include "ps5.h"
#include "ps5log.h"
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include <ps5/kernel.h>

_Static_assert(offsetof(mcontext_t, mc_rip) == 160, "native amd64 GPR prefix");
enum { RAX, RBX, RCX, RDX, RSI, RDI, RBP, RSP, R8, R9, R10, R11, R12, R13,
 R14, R15, RIP, FLAGS, REGISTER_COUNT };
static uint64_t registers[REGISTER_COUNT];
static int fault_pipe[2];
static atomic_int claimed, ready;
static char *text(char *out, const char *value) { while (*value) *out++ = *value++; return out; }
static char *hex(char *out, uint64_t value) {
 for (unsigned shift = 64; shift; shift -= 4) *out++ = "0123456789abcdef"[(value >> (shift-4)) & 15];
 return out;
}
static void line(const char *label, uint64_t first, uint64_t second) {
 char message[192], *out = text(message, label);
 out = hex(out, first); *out++ = ' '; out = hex(out, second); *out++ = '\n';
 ps5log_emergency_write(message, out-message);
}
static int memory_read(uintptr_t address, void *destination, size_t length) {
 unsigned char *out = destination;
 while (length) {
  size_t chunk = 4096 - (address & 4095);
  if (chunk > length) chunk = length;
  if (kernel_proc_copyout(getpid(), address, out, chunk)) return -1;
  address += chunk; out += chunk; length -= chunk;
 }
 return 0;
}
static void bytes(const char *label, uintptr_t address, size_t length) {
 unsigned char data[256];
 if (memory_read(address, data, length)) { line("fault unreadable address/bytes=", address, length); return; }
 for (size_t offset = 0; offset < length; offset += 16) {
  char message[192], *out = text(message, label);
  out = hex(out, address+offset); *out++ = ' ';
  for (size_t i = 0; i < 16 && offset+i < length; ++i) {
   *out++ = "0123456789abcdef"[data[offset+i] >> 4];
   *out++ = "0123456789abcdef"[data[offset+i] & 15];
  }
  *out++ = '\n'; ps5log_emergency_write(message, out-message);
 }
}
static void *collect(void *unused) {
 (void)unused;
 if (ps5_safety_thread_stack(3)) return NULL;
 unsigned char signal; ssize_t count;
 do { count = read(fault_pipe[0], &signal, 1); } while (count < 0 && errno == EINTR);
 if (count != 1 || !atomic_load_explicit(&ready, memory_order_acquire)) return NULL;
 const char *names[] = {"rax=", "rbx=", "rcx=", "rdx=", "rsi=", "rdi=", "rbp=", "rsp=",
  "r8=", "r9=", "r10=", "r11=", "r12=", "r13=", "r14=", "r15=", "rip=", "rflags="};
 for (size_t i = 0; i < REGISTER_COUNT; ++i) line(names[i], registers[i], 0);
 bytes("fault RIP bytes ", registers[RIP], 64);
 bytes("fault stack bytes ", registers[RSP], 256);
 uintptr_t frame = registers[RBP];
 for (unsigned i = 0; i < 16; ++i) {
  uintptr_t pair[2];
  if ((frame & 7) || frame < registers[RSP] || frame-registers[RSP] > 16*1024*1024 ||
      memory_read(frame, pair, sizeof(pair))) { line("fault frame stopped index/address=", i, frame); break; }
  line("fault frame index/return=", i, pair[1]);
  if (pair[0] <= frame) break;
  frame = pair[0];
 }
 static const char done[] = "compositor extended fault capture complete\n";
 ps5log_emergency_write(done, sizeof(done)-1);
 ps5_safety_close(); ps5_process_exit(128+signal);
}
int ps5_fault_init(void) {
 if (pipe(fault_pipe)) return -1;
 pthread_t thread; int rc = pthread_create(&thread, NULL, collect, NULL);
 if (rc) { close(fault_pipe[0]); close(fault_pipe[1]); errno = rc; return -1; }
 pthread_detach(thread); return 0;
}
void ps5_fault_capture(const void *machine, int signal) {
 const mcontext_t *mc = machine;
 if (mc->mc_len < 256 || mc->mc_len > 2048) return;
 if (!atomic_exchange_explicit(&claimed, 1, memory_order_relaxed)) {
  const uint64_t saved[REGISTER_COUNT] = {mc->mc_rax, mc->mc_rbx, mc->mc_rcx,
   mc->mc_rdx, mc->mc_rsi, mc->mc_rdi, mc->mc_rbp, mc->mc_rsp, mc->mc_r8,
   mc->mc_r9, mc->mc_r10, mc->mc_r11, mc->mc_r12, mc->mc_r13, mc->mc_r14,
   mc->mc_r15, mc->mc_rip, mc->mc_rflags};
  for (size_t i = 0; i < REGISTER_COUNT; ++i) registers[i] = saved[i];
  atomic_store_explicit(&ready, 1, memory_order_release);
  const unsigned char request = signal;
  if (write(fault_pipe[1], &request, 1) != 1) return;
 }
 struct timespec start, now;
 if (clock_gettime(CLOCK_MONOTONIC, &start)) return;
 do {
  __asm__ volatile("pause");
  if (clock_gettime(CLOCK_MONOTONIC, &now)) break;
 } while (now.tv_sec-start.tv_sec < 3);
}
/* Pinned SDKv0.44 crt/rtld.h handle ABI; RTLD_LOCAL ICDs aren't in dladdr's
 * root dependency search. Traverse both root and the shared loader's handle. */
struct module;
struct link { struct module *module; struct link *next, *previous; };
struct module {
 void (*operations[7])(void); char path[1024]; void *base; unsigned long size;
 int references; struct module *parent; struct link *first, *last;
};
_Static_assert(offsetof(struct module, base) == 1080, "SDKv0.44 rtld base");
_Static_assert(offsetof(struct module, first) == 1112, "SDKv0.44 rtld dependencies");
static void modules(const struct module *module, void **seen, size_t *count) {
 for (size_t i = 0; i < *count; ++i) if (seen[i] == module->base) return;
 if (*count == 256) return;
 seen[(*count)++] = module->base;
 ps5log("fault module base=%p size=%#lx path=%s", module->base, module->size, module->path);
 for (const struct link *link = module->first; link; link = link->next) modules(link->module, seen, count);
}
void ps5_fault_modules(void *driver) {
 void *seen[256]; size_t count = 0;
 const struct module *root = dlopen(NULL, RTLD_NOW);
 if (root) modules(root, seen, &count);
 if (driver) modules(driver, seen, &count);
}
