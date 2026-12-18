/* The PS5 services the vkr sources call (direct memory, the linear-memory admission, the Vulkan symbol resolver, the BSD thread id), for the Linux host build of the
 * PS5 variant of the renderer (tests/venus-context-teardown.c).  Real contexts without an instance never reach them: they refuse. */
#define _GNU_SOURCE
#include "gpud_direct.h"
#include "gpud_shm.h"
#include "ps5wl_vulkan.h"

#include <pthread.h>
#include <sys/syscall.h>
#include <unistd.h>

bool gpud_direct_available(void) { return false; }
bool gpud_direct_fits(uint64_t size) { (void)size; return false; }
void *gpud_direct_export(uint64_t memory, uint64_t size, uint64_t *handle) { (void)memory; (void)size; (void)handle; return NULL; }
void gpud_direct_drop(void *hold) { (void)hold; }
bool gpud_venus_linear_enabled(void) { return false; }
bool gpud_venus_linear_reserve(uint64_t size) { (void)size; return false; }
void gpud_venus_linear_settle(uint64_t size, bool allocated) { (void)size; (void)allocated; }
void gpud_venus_linear_release(uint64_t size) { (void)size; }
enum gpud_linear_charge gpud_venus_linear_transfer(int fd, uint64_t size) { (void)fd; (void)size; return GPUD_LINEAR_REFUSED; }
void *ps5wl_vulkan_symbol(const char *name) { (void)name; return NULL; }
int pthread_getthreadid_np(void) { return (int)syscall(SYS_gettid); }
