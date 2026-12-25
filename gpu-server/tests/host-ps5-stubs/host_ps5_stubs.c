/* The PS5 services the vkr sources call (the Vulkan symbol resolver, the BSD thread id), for the Linux host build of the
 * PS5 variant of the renderer (tests/venus-context-teardown.c).  Real contexts without an instance never reach them: they refuse. */
#define _GNU_SOURCE
#include "ps5wl_vulkan.h"

#include <dlfcn.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <unistd.h>

void *ps5wl_vulkan_symbol(const char *name) { return dlsym(RTLD_DEFAULT, name); }   /* what a test exports in RADV's place, else NULL */
int pthread_getthreadid_np(void) { return (int)syscall(SYS_gettid); }
