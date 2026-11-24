/* Host test for deps/mesa/patches/0026: ps5wl_radv_gpu_retire_state() of the RADV PS5 winsys, against the HOST-MODEL driver.
 *
 *   radv-retire-state ICD.so
 *
 * The model completes a submission inside radv_ps5_submit (it writes the sequence number to the queue's completion marker at once), so a
 * submission can never stay in flight by itself. The test makes it: the queue's marker is a 16 KiB window buffer right after the 16 MiB ring
 * (the queue's first two allocations, at RADV_PS5_WINDOW_BASE = 2<<32 in the model), and the harness writes an older sequence number into it,
 * which is exactly what the GPU not having run the submission yet looks like to radv_ps5_queue_poll. The harness checks first that the word at
 * that address holds the sequence of every submission (stats.submissions), so a layout change is caught, not trusted. The queue's completed
 * sequence only ever moves forward and the Vulkan runtime polls it from its own thread, so the older number must be in the marker from the
 * moment the model writes the new one: a spinner thread keeps writing it while the submission is made (in_flight_submit).
 *
 * Checks, in order: no queue -> 0; idle queue -> 0; completed submission -> 0; rewound marker -> 1 (and stays 1 on repeated reads); marker
 * advanced again -> 0; a reader thread running against a stream of submissions only sees 0 or 1; a forced stall (vkQueueWaitIdle on a rewound
 * marker: the winsys gives up after its 10 s stall timeout) -> -1; marker advanced after that -> still -1 (sticky). */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "ps5wl_radv_pmem.inc"

static int failures;
#define CHECK(cond, ...)                                                                           \
   do {                                                                                            \
      if (cond) {                                                                                  \
         printf("  ok   %s\n", #cond);                                                             \
      } else {                                                                                     \
         failures++;                                                                               \
         printf("  FAIL %s  [", #cond);                                                            \
         printf(__VA_ARGS__);                                                                      \
         printf("]\n");                                                                            \
      }                                                                                            \
   } while (0)

static int (*retire_state)(void);
static void (*stats_fn)(struct ps5wl_radv_pmem *);
static PFN_vkVoidFunction (*gipa)(VkInstance, const char *);
static PFN_vkGetDeviceProcAddr gdpa;

#define VKOK(call)                                                                                 \
   do {                                                                                            \
      VkResult r_ = (call);                                                                        \
      if (r_ != VK_SUCCESS) {                                                                      \
         printf("FATAL %s = %d\n", #call, r_);                                                     \
         exit(2);                                                                                  \
      }                                                                                            \
   } while (0)

static uint64_t submissions(void)
{
   struct ps5wl_radv_pmem s;
   stats_fn(&s);
   return s.submissions;
}

/* the Vulkan runtime may hand a submission to the winsys from a thread of its own: wait until it arrived (and the model has run it) */
static volatile uint32_t *marker;
static void wait_submitted(uint64_t count)
{
   for (int i = 0; i < 5000 && (submissions() < count || *marker != (uint32_t)count); i++)
      usleep(1000);
}

/* the window buffer right after the queue's 16 MiB ring */
#define MARKER_ADDRESS ((uintptr_t)(2ull << 32) + (16u << 20))

static bool mapped_rw(uintptr_t address)
{
   FILE *f = fopen("/proc/self/maps", "r");
   char line[512];
   bool ok = false;
   while (f && fgets(line, sizeof(line), f)) {
      unsigned long lo, hi;
      char perm[8];
      if (sscanf(line, "%lx-%lx %7s", &lo, &hi, perm) == 3 && address >= lo && address + 4 <= hi && perm[0] == 'r' && perm[1] == 'w')
         ok = true;
   }
   if (f)
      fclose(f);
   return ok;
}

static VkQueue queue;
static volatile uint32_t spin_value;
static volatile int spin_stop;
static void *spinner(void *arg)
{
   (void)arg;
   while (!spin_stop)
      *marker = spin_value;
   return NULL;
}
static VkCommandBuffer cb;
static PFN_vkQueueSubmit vkQueueSubmit;
static VkSubmitInfo *submit_info;
/* one submission the GPU has "not run": the marker holds the previous sequence number while the model would write the new one */
static uint64_t in_flight_submit(void)
{
   const uint64_t next = submissions() + 1;
   spin_value = (uint32_t)(next - 1);
   spin_stop = 0;
   pthread_t t;
   pthread_create(&t, NULL, spinner, NULL);
   VKOK(vkQueueSubmit(queue, 1, submit_info, VK_NULL_HANDLE));
   for (int i = 0; i < 5000 && submissions() < next; i++)
      usleep(1000);
   usleep(50000);
   spin_stop = 1;
   pthread_join(t, NULL);
   *marker = (uint32_t)(next - 1);
   return next;
}
static volatile int reader_stop;
static volatile int reader_bad, reader_reads;

static void *reader(void *arg)
{
   (void)arg;
   while (!reader_stop) {
      int s = retire_state();
      reader_reads++;
      if (s != 0 && s != 1)
         reader_bad = s;
   }
   return NULL;
}

int main(int argc, char **argv)
{
   if (argc != 2) {
      fprintf(stderr, "usage: %s ICD.so\n", argv[0]);
      return 2;
   }
   void *icd = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   if (!icd) {
      printf("FATAL dlopen: %s\n", dlerror());
      return 2;
   }
   gipa = (PFN_vkVoidFunction(*)(VkInstance, const char *))dlsym(icd, "vk_icdGetInstanceProcAddr");
   retire_state = (int (*)(void))dlsym(icd, "ps5wl_radv_gpu_retire_state");
   stats_fn = (void (*)(struct ps5wl_radv_pmem *))dlsym(icd, "ps5wl_radv_pmem_stats");
   if (!gipa || !stats_fn) {
      printf("FATAL the driver lacks vk_icdGetInstanceProcAddr / ps5wl_radv_pmem_stats\n");
      return 2;
   }
   if (!retire_state) {
      printf("FAIL ps5wl_radv_gpu_retire_state is not exported by the driver\n");
      return 1;
   }
   uint32_t negotiated = 5;
   ((VkResult(*)(uint32_t *))dlsym(icd, "vk_icdNegotiateLoaderICDInterfaceVersion"))(&negotiated);

   printf("1: no queue yet\n");
   CHECK(retire_state() == 0, "state=%d", retire_state());

   PFN_vkCreateInstance vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
   VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
   VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
   VkInstance instance;
   VKOK(vkCreateInstance(&ici, NULL, &instance));
   PFN_vkEnumeratePhysicalDevices vkEnumeratePhysicalDevices = (PFN_vkEnumeratePhysicalDevices)gipa(instance, "vkEnumeratePhysicalDevices");
   PFN_vkCreateDevice vkCreateDevice = (PFN_vkCreateDevice)gipa(instance, "vkCreateDevice");
   PFN_vkDestroyInstance vkDestroyInstance = (PFN_vkDestroyInstance)gipa(instance, "vkDestroyInstance");
   gdpa = (PFN_vkGetDeviceProcAddr)gipa(instance, "vkGetDeviceProcAddr");
   uint32_t n = 1;
   VkPhysicalDevice pd;
   VkResult r = vkEnumeratePhysicalDevices(instance, &n, &pd);
   if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || n < 1) {
      printf("FATAL no physical device\n");
      return 2;
   }
   float prio = 1.0f;
   VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1,
                                  .pQueuePriorities = &prio};
   VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci};
   VkDevice device;
   VKOK(vkCreateDevice(pd, &dci, NULL, &device));
#define DEV(name) PFN_##name name = (PFN_##name)gdpa(device, #name)
   DEV(vkDestroyDevice);
   DEV(vkGetDeviceQueue);
   DEV(vkCreateCommandPool);
   DEV(vkDestroyCommandPool);
   DEV(vkAllocateCommandBuffers);
   DEV(vkBeginCommandBuffer);
   DEV(vkEndCommandBuffer);
   DEV(vkQueueWaitIdle);
   DEV(vkDeviceWaitIdle);
   vkQueueSubmit = (PFN_vkQueueSubmit)gdpa(device, "vkQueueSubmit");
   vkGetDeviceQueue(device, 0, 0, &queue);

   VkCommandPoolCreateInfo cpci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = 0};
   VkCommandPool pool;
   VKOK(vkCreateCommandPool(device, &cpci, NULL, &pool));
   VkCommandBufferAllocateInfo cbai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                       .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   VKOK(vkAllocateCommandBuffers(device, &cbai, &cb));
   VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   VKOK(vkBeginCommandBuffer(cb, &bi));
   VKOK(vkEndCommandBuffer(cb));
   VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
   submit_info = &si;

   printf("2: idle queue\n");
   CHECK(retire_state() == 0, "state=%d", retire_state());
   CHECK(mapped_rw(MARKER_ADDRESS), "the queue's marker window page is where the test expects it");
   if (!mapped_rw(MARKER_ADDRESS)) {
      printf("RADV_RETIRE_STATE FAIL: cannot locate the marker\n");
      return 1;
   }
   marker = (volatile uint32_t *)MARKER_ADDRESS;
   CHECK(*marker == 0, "marker=%u", *marker);

   printf("3: a completed submission\n");
   VKOK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
   wait_submitted(1);
   uint64_t s1 = submissions();
   CHECK(s1 == 1 && *marker == 1, "submissions=%llu marker=%u (the marker holds the sequence of the last submission)", (unsigned long long)s1, *marker);
   CHECK(retire_state() == 0, "state=%d", retire_state());

   printf("4: a submission the GPU has not run\n");
   uint64_t s2 = in_flight_submit();
   CHECK(s2 == 2 && *marker == 1, "submissions=%llu marker=%u (the marker is one behind)", (unsigned long long)submissions(), *marker);
   CHECK(retire_state() == 1, "state=%d", retire_state());
   CHECK(retire_state() == 1 && retire_state() == 1, "stays 1 while the marker stays behind");
   *marker = (uint32_t)s2;
   CHECK(retire_state() == 0, "the marker caught up: state=%d", retire_state());

   printf("5: a reader thread against a stream of submissions\n");
   pthread_t t;
   pthread_create(&t, NULL, reader, NULL);
   for (int i = 0; i < 300; i++)
      VKOK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
   wait_submitted(s2 + 300);
   reader_stop = 1;
   pthread_join(t, NULL);
   CHECK(!reader_bad && reader_reads > 0, "reads=%d bad=%d", reader_reads, reader_bad);
   VKOK(vkQueueWaitIdle(queue));
   CHECK(retire_state() == 0, "state=%d", retire_state());

   printf("6: a forced stall (vkQueueWaitIdle on a marker that never moves: ~10 s)\n");
   uint64_t s3 = in_flight_submit();
   CHECK(s3 == s2 + 301 && *marker == (uint32_t)(s3 - 1), "submissions=%llu marker=%u", (unsigned long long)submissions(), *marker);
   CHECK(retire_state() == 1, "state=%d", retire_state());
   VkResult waited = vkQueueWaitIdle(queue);
   printf("   vkQueueWaitIdle = %d\n", waited);
   CHECK(waited != VK_SUCCESS, "the wait gave up");
   CHECK(retire_state() == -1, "state=%d", retire_state());
   *marker = (uint32_t)s3;
   CHECK(retire_state() == -1, "LOST is sticky after the marker advanced: state=%d", retire_state());
   CHECK(retire_state() == -1, "and on every later read: state=%d", retire_state());

   vkDeviceWaitIdle(device);
   vkDestroyCommandPool(device, pool, NULL);
   vkDestroyDevice(device, NULL);
   vkDestroyInstance(instance, NULL);
   CHECK(retire_state() == -1, "still LOST after teardown: state=%d", retire_state());

   if (failures) {
      printf("RADV_RETIRE_STATE FAIL: %d check(s) failed\n", failures);
      return 1;
   }
   printf("RADV_RETIRE_STATE PASS\n");
   return 0;
}
