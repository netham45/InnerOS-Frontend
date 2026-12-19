/* SPDX-License-Identifier: MIT */
/* A Vulkan layer for tests/vrend-wait: pauses the first vkAllocateMemory of a given size on the calling thread the way RADV's balloon wait does (Mesa 0136) -- through
 * gpud's exported ps5wl_gpud_renderer_wait_begin/_end, which let the renderer lock go for the length of the pause when vrend allows it -- and then makes the real call.
 * Zink calls vkAllocateMemory from inside a GL call of vrend on the thread that holds gpud's renderer lock, which is the shape of the BL4 shutdown stall.
 *
 *   PS5WL_TEST_WAIT_MIN_BYTES   an allocation of at least this size is a candidate (default 32 MiB)
 *   PS5WL_TEST_WAIT_ARM         a file: nothing is paused until it exists (the runner creates it once every client is drawing)
 *   PS5WL_TEST_WAIT_VERBOSE     1: say which candidates were not paused
 *   PS5WL_TEST_WAIT_MS          the length of the pause (default 1500)
 *   PS5WL_TEST_WAIT_COUNT       how many allocations are paused (default 1)
 *   PS5WL_TEST_WAIT_NO_RELEASE  1: sleep with the lock held (the behaviour before Mesa 0136 / vrend 0172; the control run)
 *   PS5WL_TEST_WAIT_LOG         file that gets one line per pause: "<begin_ns> <end_ns> <released: 1 lock let go for the pause, 0 held> <bytes>" (CLOCK_MONOTONIC)
 * Only an allocation made by a thread that holds the renderer lock, at a point where vrend lets it go, is paused (the first PS5WL_TEST_WAIT_COUNT of them); the control run lets go and
 * takes the lock back at once, to find that out, and then sleeps with it held.
 * Built as a shared object plus tests/vrend-wait/layer.json; enabled with VK_LAYER_PATH and VK_INSTANCE_LAYERS=VK_LAYER_ps5wl_test_wait. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#define EXPORT __attribute__((visibility("default")))

static PFN_vkGetInstanceProcAddr next_gipa;
static PFN_vkGetDeviceProcAddr next_gdpa;
static VkInstance instance;
static PFN_vkAllocateMemory real_allocate;
static atomic_uint paused;

static uint64_t now_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint64_t env_u64(const char *name, uint64_t def)
{
   const char *v = getenv(name);
   return v && *v ? strtoull(v, NULL, 0) : def;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_AllocateMemory(VkDevice device, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *alloc, VkDeviceMemory *mem)
{
   static void *(*begin)(void);
   static void (*end)(void *);
   if (!begin) {
      begin = (void *(*)(void))dlsym(RTLD_DEFAULT, "ps5wl_gpud_renderer_wait_begin");
      end = (void (*)(void *))dlsym(RTLD_DEFAULT, "ps5wl_gpud_renderer_wait_end");
   }
   const char *arm = getenv("PS5WL_TEST_WAIT_ARM");
   const bool armed = !arm || access(arm, F_OK) == 0;
   const bool verbose = env_u64("PS5WL_TEST_WAIT_VERBOSE", 0) != 0;
   if (armed && begin && end && info->allocationSize >= env_u64("PS5WL_TEST_WAIT_MIN_BYTES", 32u << 20) && atomic_load(&paused) < env_u64("PS5WL_TEST_WAIT_COUNT", 1)) {
      /* an allocation on a thread that holds the renderer lock at a point where vrend lets it go: begin() released it.  Any other allocation (the thread does not hold the lock, or the
       * release is refused) is not what this test is about and goes on unpaused. */
      void *token = begin();
      if (token) {
         const bool control = env_u64("PS5WL_TEST_WAIT_NO_RELEASE", 0) != 0;
         if (control) {
            end(token);        /* the lock is back: sleep with it held, the way a wait without the release does */
            token = NULL;
         }
         if (atomic_fetch_add(&paused, 1) < env_u64("PS5WL_TEST_WAIT_COUNT", 1)) {
            const uint64_t t0 = now_ns();
            usleep((useconds_t)(env_u64("PS5WL_TEST_WAIT_MS", 1500) * 1000));
            const uint64_t t1 = now_ns();
            if (token)
               end(token);
            const char *log = getenv("PS5WL_TEST_WAIT_LOG");
            FILE *f = log ? fopen(log, "a") : NULL;
            if (f) {
               fprintf(f, "%llu %llu %d %llu\n", (unsigned long long)t0, (unsigned long long)t1, !control, (unsigned long long)info->allocationSize);
               fclose(f);
            }
            fprintf(stderr, "vrend-wait-layer: paused vkAllocateMemory(%llu bytes) for %llu ms, lock %s\n", (unsigned long long)info->allocationSize,
                    (unsigned long long)((t1 - t0) / 1000000), control ? "held" : "released");
         } else if (token) {
            end(token);
         }
      } else if (verbose) {
         fprintf(stderr, "vrend-wait-layer: vkAllocateMemory(%llu bytes): not at a point where the lock is held and can be let go\n", (unsigned long long)info->allocationSize);
      }
   }
   return real_allocate(device, info, alloc, mem);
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
   if (r == VK_SUCCESS)
      real_allocate = (PFN_vkAllocateMemory)next_gdpa(*out, "vkAllocateMemory");
   return r;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL layer_gdpa(VkDevice device, const char *name)
{
   if (!strcmp(name, "vkAllocateMemory"))
      return (PFN_vkVoidFunction)layer_AllocateMemory;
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
