/* SPDX-License-Identifier: MIT */
/* A Vulkan layer for tests/zink-readback: logs every vkQueueSubmit / vkQueueSubmit2 of gpud-host, and gives each submission a fixed latency before it reaches the (lavapipe) queue,
 * the way the console's GPU takes milliseconds to start a submission (the kick thread's cadence, deps/mesa/patches/0091).  A GL read-back is a submission and a wait for it, so its
 * cost is the number of submissions it makes times that latency: the layer makes a read-back that makes two submissions twice as slow as one that makes one, as on the console.
 *
 *   PS5WL_TEST_RB_LOG        file that gets one line per submission: "<CLOCK_MONOTONIC ns> <thread id>" (O_APPEND, one write each)
 *   PS5WL_TEST_RB_SUBMIT_US  microseconds each submission sleeps before it is submitted (default 0).  vkQueueSubmit is externally synchronized, so the sleep is under the queue's lock
 *                            (Zink's queue_lock): other contexts' submissions wait behind it, the in-order single queue of the console.
 *   PS5WL_TEST_RB_BACKTRACE  1: every submission also writes its call chain to stderr (backtrace_symbols_fd; resolve the +0x offsets of libgallium with addr2line -f -e): what made it
 * Built as a shared object plus layer.json; enabled with VK_LAYER_PATH and VK_INSTANCE_LAYERS=VK_LAYER_ps5wl_test_readback. */
#define _GNU_SOURCE
#include <execinfo.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#define EXPORT __attribute__((visibility("default")))

static PFN_vkGetInstanceProcAddr next_gipa;
static PFN_vkGetDeviceProcAddr next_gdpa;
static VkInstance instance;
static PFN_vkQueueSubmit real_submit;
static PFN_vkQueueSubmit2 real_submit2;
static int log_fd = -2;
static unsigned latency_us;

static uint64_t now_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void submitted(void)
{
   if (log_fd == -2) {
      const char *path = getenv("PS5WL_TEST_RB_LOG");
      const char *us = getenv("PS5WL_TEST_RB_SUBMIT_US");
      latency_us = us ? (unsigned)strtoul(us, NULL, 0) : 0;
      log_fd = path ? open(path, O_WRONLY | O_APPEND | O_CREAT, 0644) : -1;
   }
   if (log_fd >= 0) {
      char line[64];
      const int n = snprintf(line, sizeof(line), "%llu %ld\n", (unsigned long long)now_ns(), (long)syscall(SYS_gettid));
      if (write(log_fd, line, (size_t)n) < 0)
         perror("zink-readback-layer: log");
   }
   if (getenv("PS5WL_TEST_RB_BACKTRACE")) {
      void *frames[40];
      const int n = backtrace(frames, 40);
      dprintf(2, "zink-readback-layer: submission in thread %ld\n", (long)syscall(SYS_gettid));
      backtrace_symbols_fd(frames, n, 2);
   }
   if (latency_us)
      usleep(latency_us);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_QueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo *info, VkFence fence)
{
   submitted();
   return real_submit(queue, count, info, fence);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_QueueSubmit2(VkQueue queue, uint32_t count, const VkSubmitInfo2 *info, VkFence fence)
{
   submitted();
   return real_submit2(queue, count, info, fence);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateInstance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *alloc, VkInstance *out)
{
   VkLayerInstanceCreateInfo *link = (VkLayerInstanceCreateInfo *)ci->pNext;
   while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && link->function == VK_LAYER_LINK_INFO))
      link = (VkLayerInstanceCreateInfo *)link->pNext;
   if (!link)
      return VK_ERROR_INITIALIZATION_FAILED;
   next_gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
   link->u.pLayerInfo = link->u.pLayerInfo->pNext;
   PFN_vkCreateInstance create = (PFN_vkCreateInstance)next_gipa(VK_NULL_HANDLE, "vkCreateInstance");
   const VkResult r = create(ci, alloc, out);
   if (r == VK_SUCCESS)
      instance = *out;
   return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *alloc, VkDevice *out)
{
   VkLayerDeviceCreateInfo *link = (VkLayerDeviceCreateInfo *)ci->pNext;
   while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && link->function == VK_LAYER_LINK_INFO))
      link = (VkLayerDeviceCreateInfo *)link->pNext;
   if (!link)
      return VK_ERROR_INITIALIZATION_FAILED;
   PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
   next_gdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
   link->u.pLayerInfo = link->u.pLayerInfo->pNext;
   PFN_vkCreateDevice create = (PFN_vkCreateDevice)gipa(instance, "vkCreateDevice");
   const VkResult r = create(phys, ci, alloc, out);
   if (r == VK_SUCCESS) {
      real_submit = (PFN_vkQueueSubmit)next_gdpa(*out, "vkQueueSubmit");
      real_submit2 = (PFN_vkQueueSubmit2)next_gdpa(*out, "vkQueueSubmit2");
      if (!real_submit2)
         real_submit2 = (PFN_vkQueueSubmit2)next_gdpa(*out, "vkQueueSubmit2KHR");
   }
   return r;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL layer_gdpa(VkDevice device, const char *name)
{
   if (!strcmp(name, "vkQueueSubmit"))
      return (PFN_vkVoidFunction)layer_QueueSubmit;
   if (!strcmp(name, "vkQueueSubmit2") || !strcmp(name, "vkQueueSubmit2KHR"))
      return real_submit2 ? (PFN_vkVoidFunction)layer_QueueSubmit2 : NULL;
   if (!strcmp(name, "vkGetDeviceProcAddr"))
      return (PFN_vkVoidFunction)layer_gdpa;
   return next_gdpa ? next_gdpa(device, name) : NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL layer_gipa(VkInstance inst, const char *name)
{
   if (!strcmp(name, "vkCreateInstance"))
      return (PFN_vkVoidFunction)layer_CreateInstance;
   if (!strcmp(name, "vkCreateDevice"))
      return (PFN_vkVoidFunction)layer_CreateDevice;
   if (!strcmp(name, "vkGetInstanceProcAddr"))
      return (PFN_vkVoidFunction)layer_gipa;
   if (!strcmp(name, "vkGetDeviceProcAddr"))
      return (PFN_vkVoidFunction)layer_gdpa;
   return next_gipa ? next_gipa(inst, name) : NULL;
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *v)
{
   if (v->loaderLayerInterfaceVersion < 2)
      return VK_ERROR_INITIALIZATION_FAILED;
   v->loaderLayerInterfaceVersion = 2;
   v->pfnGetInstanceProcAddr = layer_gipa;
   v->pfnGetDeviceProcAddr = layer_gdpa;
   v->pfnGetPhysicalDeviceProcAddr = NULL;
   return VK_SUCCESS;
}
