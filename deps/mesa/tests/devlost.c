// libvulkan.so.1 shim (soname libvulkan.so.1, placed first in LD_LIBRARY_PATH like failpipe.c): after DEVLOST_AFTER successful queue submissions every
// vkQueueSubmit / vkQueueSubmit2(KHR) returns VK_ERROR_DEVICE_LOST and so do vkQueueWaitIdle / vkWaitSemaphores(KHR) / vkDeviceWaitIdle from then on: a GPU
// that stopped answering, the way the RADV PS5 winsys reports it after its 10 s stall check ("zink: DEVICE LOST!", A3).  Host stand-in only.
// DEVLOST_AFTER=N (default 40).  Counts to stderr at exit.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <vulkan/vulkan_core.h>

static void *realh;
static void *loadreal(void) { if (!realh) { realh = dlopen(getenv("FAILPIPE_REAL"), RTLD_NOW | RTLD_LOCAL); if (!realh) { fprintf(stderr, "devlost: cannot load real loader\n"); abort(); } } return realh; }
static PFN_vkGetDeviceProcAddr real_gdpa;
static PFN_vkGetInstanceProcAddr real_gipa;
static PFN_vkQueueSubmit real_submit;
static PFN_vkQueueSubmit2 real_submit2;
static PFN_vkQueueWaitIdle real_qwi;
static PFN_vkDeviceWaitIdle real_dwi;
static PFN_vkWaitSemaphores real_ws;
static atomic_uint submits, lost_hits;
static unsigned after = 40;

static int lost(void) { return atomic_load(&submits) >= after; }
static VKAPI_ATTR VkResult VKAPI_CALL my_submit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f)
{
    if (n && lost()) { if (atomic_fetch_add(&lost_hits, 1) == 0) fprintf(stderr, "devlost: queue submit #%u -> VK_ERROR_DEVICE_LOST (injected)\n", atomic_load(&submits) + 1); return VK_ERROR_DEVICE_LOST; }
    if (n) atomic_fetch_add(&submits, 1);
    return real_submit(q, n, si, f);
}
static VKAPI_ATTR VkResult VKAPI_CALL my_submit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *si, VkFence f)
{
    if (n && lost()) { if (atomic_fetch_add(&lost_hits, 1) == 0) fprintf(stderr, "devlost: queue submit2 #%u -> VK_ERROR_DEVICE_LOST (injected)\n", atomic_load(&submits) + 1); return VK_ERROR_DEVICE_LOST; }
    if (n) atomic_fetch_add(&submits, 1);
    return real_submit2(q, n, si, f);
}
static VKAPI_ATTR VkResult VKAPI_CALL my_qwi(VkQueue q) { return lost() ? VK_ERROR_DEVICE_LOST : real_qwi(q); }
static VKAPI_ATTR VkResult VKAPI_CALL my_dwi(VkDevice d) { return lost() ? VK_ERROR_DEVICE_LOST : real_dwi(d); }
static VKAPI_ATTR VkResult VKAPI_CALL my_ws(VkDevice d, const VkSemaphoreWaitInfo *i, uint64_t t) { return lost() ? VK_ERROR_DEVICE_LOST : real_ws(d, i, t); }

static PFN_vkVoidFunction wrap(const char *name, PFN_vkVoidFunction f)
{
    if (!f) return f;
    if (!strcmp(name, "vkQueueSubmit")) { real_submit = (PFN_vkQueueSubmit)f; return (PFN_vkVoidFunction)my_submit; }
    if (!strcmp(name, "vkQueueSubmit2") || !strcmp(name, "vkQueueSubmit2KHR")) { real_submit2 = (PFN_vkQueueSubmit2)f; return (PFN_vkVoidFunction)my_submit2; }
    if (!strcmp(name, "vkQueueWaitIdle")) { real_qwi = (PFN_vkQueueWaitIdle)f; return (PFN_vkVoidFunction)my_qwi; }
    if (!strcmp(name, "vkDeviceWaitIdle")) { real_dwi = (PFN_vkDeviceWaitIdle)f; return (PFN_vkVoidFunction)my_dwi; }
    if (!strcmp(name, "vkWaitSemaphores") || !strcmp(name, "vkWaitSemaphoresKHR")) { real_ws = (PFN_vkWaitSemaphores)f; return (PFN_vkVoidFunction)my_ws; }
    return f;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice d, const char *name)
{
    if (!real_gdpa) real_gdpa = dlsym(loadreal(), "vkGetDeviceProcAddr");
    return wrap(name, real_gdpa(d, name));
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance i, const char *name)
{
    if (!real_gipa) real_gipa = dlsym(loadreal(), "vkGetInstanceProcAddr");
    if (!strcmp(name, "vkGetDeviceProcAddr")) { if (!real_gdpa) real_gdpa = (PFN_vkGetDeviceProcAddr)real_gipa(i, name); return (PFN_vkVoidFunction)vkGetDeviceProcAddr; }
    return wrap(name, real_gipa(i, name));
}
#ifndef PR_SET_PTRACER
#define PR_SET_PTRACER 0x59616d61
#endif
__attribute__((constructor)) static void ctor(void) { prctl(PR_SET_PTRACER, (unsigned long)-1, 0, 0, 0); /* yama: let the test harness attach gdb to this process */ const char *e = getenv("DEVLOST_AFTER"); if (e) after = (unsigned)atoi(e); }
__attribute__((destructor)) static void dtor(void) { fprintf(stderr, "devlost: submits ok=%u refused=%u\n", atomic_load(&submits), atomic_load(&lost_hits)); }
