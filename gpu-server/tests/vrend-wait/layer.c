/* SPDX-License-Identifier: MIT */
/* A Vulkan layer for tests/vrend-wait: pauses the first vkAllocateMemory of a given size on the calling thread the way RADV's long sync wait does (Mesa 0144) -- through
 * gpud's exported ps5wl_gpud_renderer_wait_begin/_end, which let the renderer lock go for the length of the pause when vrend allows it -- and then makes the real call.
 * Zink calls vkAllocateMemory from inside a GL call of vrend on the thread that holds gpud's renderer lock, which is the shape of the BL4 shutdown stall.
 *
 *   PS5WL_TEST_WAIT_MIN_BYTES   an allocation of at least this size is a candidate (default 32 MiB)
 *   PS5WL_TEST_WAIT_ARM         a file: nothing is paused until it exists (the runner creates it once every client is drawing)
 *   PS5WL_TEST_WAIT_VERBOSE     1: say which candidates were not paused
 *   PS5WL_TEST_WAIT_MS          the length of the pause (default 1500)
 *   PS5WL_TEST_WAIT_COUNT       how many allocations are paused (default 1)
 *   PS5WL_TEST_WAIT_MODE        coop (default): the pause goes through the wait hooks and may let the lock go; blind: it knows nothing of the lock (an allocator asleep on a mutex);
 *                               control: the hooks are used and the lock is taken back, the pause sleeps holding it
 *   PS5WL_TEST_WAIT_ON          alloc (default): the pause is in vkAllocateMemory; wait: in vkWaitForFences / vkWaitSemaphores (a wait for the GPU)
 *   PS5WL_TEST_WAIT_WHERE       lock (default): only an allocation made by a thread that holds the renderer lock is paused; request: by a thread serving a guest GL request; any
 *   PS5WL_TEST_WAIT_LOG         file that gets one line per pause: "<begin_ns> <end_ns> <released by the hook> <bytes> <lock held at the call> <guest request thread>" (CLOCK_MONOTONIC)
 * PS5WL_TEST_SUBMIT_LOG: at exit, "<vkQueueSubmit calls after the arm made by a thread that held the renderer lock> <by a thread that did not>" (a GL context's unbind flushes in Zink: an eglMakeCurrent(NULL)
 * under the lock shows here).
 * The thread's state comes from gpud-host's exported ps5wl_gpud_test_lock_state().
 * Built as a shared object plus tests/vrend-wait/layer.json; enabled with VK_LAYER_PATH and VK_INSTANCE_LAYERS=VK_LAYER_ps5wl_test_wait. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <execinfo.h>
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
static PFN_vkWaitForFences real_wait_fences;
static PFN_vkWaitSemaphores real_wait_semaphores;
static atomic_uint paused;
static atomic_uint submits_held, submits_unheld;   /* vkQueueSubmit calls after the arm, by whether the calling thread held the renderer lock (tests/vrend-wait --no-submit-under-lock) */
static PFN_vkQueueSubmit real_queue_submit;
static PFN_vkQueueSubmit2 real_queue_submit2;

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

static void maybe_pause(uint64_t size, bool is_wait)
{
   static void *(*begin)(void);
   static void (*end)(void *);
   static int (*lock_state)(void);
   if (!begin) {
      begin = (void *(*)(void))dlsym(RTLD_DEFAULT, "ps5wl_gpud_renderer_wait_begin");
      end = (void (*)(void *))dlsym(RTLD_DEFAULT, "ps5wl_gpud_renderer_wait_end");
      lock_state = (int (*)(void))dlsym(RTLD_DEFAULT, "ps5wl_gpud_test_lock_state");
   }
   /* PS5WL_TEST_WAIT_MODE: coop = the pause goes through the wait hooks (RADV's long sync wait, Mesa 0144) and may let the renderer lock go; blind = a pause that knows nothing of the
    * lock (an allocator that sleeps on a mutex: the 2026-12-20 SDK allocator stalls); control = the hooks are used and the lock is taken back, the pause sleeps holding it.
    * PS5WL_TEST_WAIT_WHERE: lock = only an allocation made by a thread that holds the renderer lock; request = by a thread serving a guest GL request; any. */
   const char *mode = getenv("PS5WL_TEST_WAIT_MODE");
   const char *where = getenv("PS5WL_TEST_WAIT_WHERE");
   const bool is_blind = mode && !strcmp(mode, "blind"), is_control = mode && !strcmp(mode, "control");
   const char *arm = getenv("PS5WL_TEST_WAIT_ARM");
   const bool armed = !arm || access(arm, F_OK) == 0;
   const char *on = getenv("PS5WL_TEST_WAIT_ON");        /* alloc (default): vkAllocateMemory; wait: vkWaitForFences / vkWaitSemaphores (a wait for the GPU) */
   if ((on && (!strcmp(on, "state") || !strcmp(on, "bind"))) || is_wait != (on && !strcmp(on, "wait")))      /* state: tests/vrend-wait/state_delay.c does the pausing */
      return;
   const bool verbose = env_u64("PS5WL_TEST_WAIT_VERBOSE", 0) != 0;
   if (armed && begin && end && (is_wait || size >= env_u64("PS5WL_TEST_WAIT_MIN_BYTES", 32u << 20)) && atomic_load(&paused) < env_u64("PS5WL_TEST_WAIT_COUNT", 1)) {
      const int state = lock_state ? lock_state() : 0;
      const bool held = state & 1, request = state & 2;
      if (verbose)
         fprintf(stderr, "vrend-wait-layer: %s(%llu bytes) held=%d request=%d\n", is_wait ? "wait" : "vkAllocateMemory", (unsigned long long)size, held, request);
      const bool here = !where || !strcmp(where, "lock") ? held : !strcmp(where, "request") ? request : true;
      if (here && atomic_fetch_add(&paused, 1) < env_u64("PS5WL_TEST_WAIT_COUNT", 1)) {
         void *token = is_blind ? NULL : begin();
         const bool released = token != NULL;
         if (is_control && token) {
            end(token);        /* the lock is back: sleep with it held, the way a wait without the release does */
            token = NULL;
         }
         if (env_u64("PS5WL_TEST_WAIT_BT", 0)) {      /* where the paused call came from (gpud-host is linked -rdynamic) */
            void *frames[40];
            const int n = backtrace(frames, 40);
            backtrace_symbols_fd(frames, n, 2);
         }
         const uint64_t t0 = now_ns();
         usleep((useconds_t)(env_u64("PS5WL_TEST_WAIT_MS", 1500) * 1000));
         const uint64_t t1 = now_ns();
         if (token)
            end(token);
         const char *log = getenv("PS5WL_TEST_WAIT_LOG");
         FILE *f = log ? fopen(log, "a") : NULL;
         if (f) {
            fprintf(f, "%llu %llu %d %llu %d %d\n", (unsigned long long)t0, (unsigned long long)t1, released && !is_control, (unsigned long long)size, held, request);
            fclose(f);
         }
         fprintf(stderr, "vrend-wait-layer: paused %s(%llu bytes) for %llu ms, mode %s, lock held at the call: %d, released by the hook: %d\n", is_wait ? "wait" : "vkAllocateMemory", (unsigned long long)size,
                 (unsigned long long)((t1 - t0) / 1000000), mode ? mode : "coop", held, released && !is_control);
      }
   }
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_AllocateMemory(VkDevice device, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *alloc, VkDeviceMemory *mem)
{
   maybe_pause(info->allocationSize, false);
   return real_allocate(device, info, alloc, mem);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_WaitForFences(VkDevice device, uint32_t n, const VkFence *fences, VkBool32 all, uint64_t timeout)
{
   if (timeout >= 1000000)       /* a real wait, not a poll */
      maybe_pause(0, true);
   return real_wait_fences(device, n, fences, all, timeout);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_WaitSemaphores(VkDevice device, const VkSemaphoreWaitInfo *info, uint64_t timeout)
{
   if (timeout >= 1000000)
      maybe_pause(0, true);
   return real_wait_semaphores(device, info, timeout);
}


static void count_submit(void)
{
   static int (*lock_state)(void);
   if (!lock_state)
      lock_state = (int (*)(void))dlsym(RTLD_DEFAULT, "ps5wl_gpud_test_lock_state");
   const char *arm = getenv("PS5WL_TEST_WAIT_ARM");
   if (!lock_state || (arm && access(arm, F_OK)))
      return;
   atomic_fetch_add(lock_state() & 1 ? &submits_held : &submits_unheld, 1);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_QueueSubmit(VkQueue queue, uint32_t n, const VkSubmitInfo *info, VkFence fence)
{
   count_submit();
   return real_queue_submit(queue, n, info, fence);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_QueueSubmit2(VkQueue queue, uint32_t n, const VkSubmitInfo2 *info, VkFence fence)
{
   count_submit();
   return real_queue_submit2(queue, n, info, fence);
}

__attribute__((destructor)) static void report_submits(void)
{
   const char *log = getenv("PS5WL_TEST_SUBMIT_LOG");
   FILE *f = log ? fopen(log, "a") : NULL;
   if (f) {
      fprintf(f, "%u %u\n", atomic_load(&submits_held), atomic_load(&submits_unheld));
      fclose(f);
   }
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
      real_allocate = (PFN_vkAllocateMemory)next_gdpa(*out, "vkAllocateMemory");
      real_wait_fences = (PFN_vkWaitForFences)next_gdpa(*out, "vkWaitForFences");
      real_wait_semaphores = (PFN_vkWaitSemaphores)next_gdpa(*out, "vkWaitSemaphores");
      real_queue_submit = (PFN_vkQueueSubmit)next_gdpa(*out, "vkQueueSubmit");
      real_queue_submit2 = (PFN_vkQueueSubmit2)next_gdpa(*out, "vkQueueSubmit2");
   }
   return r;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL layer_gdpa(VkDevice device, const char *name)
{
   if (!strcmp(name, "vkAllocateMemory"))
      return (PFN_vkVoidFunction)layer_AllocateMemory;
   if (!strcmp(name, "vkWaitForFences") && real_wait_fences)
      return (PFN_vkVoidFunction)layer_WaitForFences;
   if (!strcmp(name, "vkWaitSemaphores") && real_wait_semaphores)
      return (PFN_vkVoidFunction)layer_WaitSemaphores;
   if (!strcmp(name, "vkQueueSubmit") && real_queue_submit)
      return (PFN_vkVoidFunction)layer_QueueSubmit;
   if (!strcmp(name, "vkQueueSubmit2") && real_queue_submit2)
      return (PFN_vkVoidFunction)layer_QueueSubmit2;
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
