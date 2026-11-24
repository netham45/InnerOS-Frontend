/* Host test for deps/mesa/patches/0025: drives the host-model RADV (the PS5 winsys with the model platform) through the Vulkan API, reading
 * the winsys's P-MEM counters (ps5wl_radv_pmem_stats) around buffer, host-pointer import and command buffer work.
 *
 *   radv-pmem-counters ICD.so MODE      MODE: absent | zero | one   (what ps5wl_venus_gpu_granted answers: the LD_PRELOADed shim
 *                                        radv-pmem-granted.so, none for "absent"; radv-pmem-counters.py sets it up)
 *
 * The ICD is loaded without the Vulkan loader (vk_icdGetInstanceProcAddr). struct ps5wl_radv_pmem is taken from the patch by the
 * driver script (ps5wl_radv_pmem.inc), so the test uses exactly the layout the winsys exports. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "ps5wl_radv_pmem.inc"

static void (*stats_fn)(struct ps5wl_radv_pmem *);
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

static struct ps5wl_radv_pmem snap(void)
{
   struct ps5wl_radv_pmem s;
   memset(&s, 0xee, sizeof(s));
   stats_fn(&s);
   return s;
}
#define D(a, b, f) ((int64_t)((a).f - (b).f))

static PFN_vkVoidFunction (*gipa)(VkInstance, const char *);
static PFN_vkGetDeviceProcAddr gdpa;
#define INST(name) PFN_##name name = (PFN_##name)gipa(instance, #name)
#define DEV(name) PFN_##name name = (PFN_##name)gdpa(device, #name)

#define VKOK(call)                                                                                 \
   do {                                                                                            \
      VkResult r_ = (call);                                                                        \
      if (r_ != VK_SUCCESS) {                                                                      \
         printf("FATAL %s = %d\n", #call, r_);                                                     \
         exit(2);                                                                                  \
      }                                                                                            \
   } while (0)

static uint32_t find_type(const VkPhysicalDeviceMemoryProperties *mp, uint32_t bits, VkMemoryPropertyFlags want)
{
   for (uint32_t i = 0; i < mp->memoryTypeCount; i++)
      if ((bits & (1u << i)) && (mp->memoryTypes[i].propertyFlags & want) == want)
         return i;
   for (uint32_t i = 0; i < mp->memoryTypeCount; i++)
      if (bits & (1u << i))
         return i;
   printf("FATAL no memory type\n");
   exit(2);
}

int main(int argc, char **argv)
{
   if (argc != 3) {
      fprintf(stderr, "usage: %s ICD.so absent|zero|one\n", argv[0]);
      return 2;
   }
   const char *mode = argv[2];
   void *icd = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   if (!icd) {
      printf("FATAL dlopen: %s\n", dlerror());
      return 2;
   }
   gipa = (PFN_vkVoidFunction(*)(VkInstance, const char *))dlsym(icd, "vk_icdGetInstanceProcAddr");
   stats_fn = (void (*)(struct ps5wl_radv_pmem *))dlsym(icd, "ps5wl_radv_pmem_stats");
   if (!gipa) {
      printf("FATAL no vk_icdGetInstanceProcAddr\n");
      return 2;
   }
   if (!stats_fn) {
      printf("FAIL ps5wl_radv_pmem_stats is not exported by the driver\n");
      return 1;
   }
   uint32_t negotiated = 5;
   ((VkResult(*)(uint32_t *))dlsym(icd, "vk_icdNegotiateLoaderICDInterfaceVersion"))(&negotiated);
   stats_fn(NULL); /* NULL must be harmless */

   struct ps5wl_radv_pmem s0 = snap();
   printf("mode=%s start: bo_creates=%llu dmem_allocs=%llu\n", mode, (unsigned long long)s0.bo_creates,
          (unsigned long long)s0.dmem_allocs);

   PFN_vkCreateInstance vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
   VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
   VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
   VkInstance instance;
   VKOK(vkCreateInstance(&ici, NULL, &instance));
   INST(vkDestroyInstance);
   INST(vkEnumeratePhysicalDevices);
   INST(vkGetPhysicalDeviceMemoryProperties);
   INST(vkEnumerateDeviceExtensionProperties);
   INST(vkCreateDevice);
   gdpa = (PFN_vkGetDeviceProcAddr)gipa(instance, "vkGetDeviceProcAddr");
   uint32_t n = 1;
   VkPhysicalDevice pd;
   VkResult r = vkEnumeratePhysicalDevices(instance, &n, &pd);
   if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || n < 1) {
      printf("FATAL no physical device (%d, n=%u)\n", r, n);
      return 2;
   }
   VkPhysicalDeviceMemoryProperties mp;
   vkGetPhysicalDeviceMemoryProperties(pd, &mp);
   uint32_t next = 0;
   vkEnumerateDeviceExtensionProperties(pd, NULL, &next, NULL);
   VkExtensionProperties *exts = calloc(next, sizeof(*exts));
   vkEnumerateDeviceExtensionProperties(pd, NULL, &next, exts);
   bool have_host = false;
   for (uint32_t i = 0; i < next; i++)
      if (!strcmp(exts[i].extensionName, "VK_EXT_external_memory_host"))
         have_host = true;
   printf("VK_EXT_external_memory_host: %s\n", have_host ? "yes" : "NO");

   float prio = 1.0f;
   VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1,
                                  .pQueuePriorities = &prio};
   const char *devext[] = {"VK_EXT_external_memory_host"};
   VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
                             .enabledExtensionCount = have_host ? 1 : 0, .ppEnabledExtensionNames = devext};
   VkDevice device;
   VKOK(vkCreateDevice(pd, &dci, NULL, &device));
   DEV(vkDestroyDevice);
   DEV(vkGetDeviceQueue);
   DEV(vkCreateBuffer);
   DEV(vkDestroyBuffer);
   DEV(vkGetBufferMemoryRequirements);
   DEV(vkAllocateMemory);
   DEV(vkFreeMemory);
   DEV(vkBindBufferMemory);
   DEV(vkCreateCommandPool);
   DEV(vkDestroyCommandPool);
   DEV(vkAllocateCommandBuffers);
   DEV(vkBeginCommandBuffer);
   DEV(vkEndCommandBuffer);
   DEV(vkResetCommandBuffer);
   DEV(vkCreateShaderModule);
   DEV(vkDestroyShaderModule);
   DEV(vkCreatePipelineLayout);
   DEV(vkDestroyPipelineLayout);
   DEV(vkCreateComputePipelines);
   DEV(vkDestroyPipeline);
   DEV(vkCmdBindPipeline);
   DEV(vkCmdDispatch);
   DEV(vkQueueSubmit);
   DEV(vkQueueWaitIdle);
   DEV(vkDeviceWaitIdle);
   PFN_vkGetMemoryHostPointerPropertiesEXT vkGetMemoryHostPointerPropertiesEXT =
      (PFN_vkGetMemoryHostPointerPropertiesEXT)gdpa(device, "vkGetMemoryHostPointerPropertiesEXT");
   VkQueue queue;
   vkGetDeviceQueue(device, 0, 0, &queue);

   /* ---- A: buffers through vkAllocateMemory / vkFreeMemory ------------------------------------------------------------------ */
   printf("A: %d x vkAllocateMemory/vkFreeMemory\n", 40);
   VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 256 * 1024,
                             .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                             .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
   struct ps5wl_radv_pmem a0 = snap();
   for (int i = 0; i < 40; i++) {
      VkBuffer b;
      VKOK(vkCreateBuffer(device, &bci, NULL, &b));
      VkMemoryRequirements req;
      vkGetBufferMemoryRequirements(device, b, &req);
      VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                                  .memoryTypeIndex = find_type(&mp, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)};
      VkDeviceMemory m;
      VKOK(vkAllocateMemory(device, &mai, NULL, &m));
      VKOK(vkBindBufferMemory(device, b, m, 0));
      if (i == 20) {
         struct ps5wl_radv_pmem mid = snap();
         CHECK(D(mid, a0, bo_live) == 1 && D(mid, a0, bo_live_bytes) >= 256 * 1024, "live=%lld bytes=%lld", (long long)D(mid, a0, bo_live),
               (long long)D(mid, a0, bo_live_bytes));
      }
      vkFreeMemory(device, m, NULL);
      vkDestroyBuffer(device, b, NULL);
   }
   struct ps5wl_radv_pmem a1 = snap();
   CHECK(D(a1, a0, bo_creates) == 40, "creates=%lld", (long long)D(a1, a0, bo_creates));
   CHECK(D(a1, a0, bo_destroys) == 40, "destroys=%lld", (long long)D(a1, a0, bo_destroys));
   CHECK(D(a1, a0, bo_live) == 0 && D(a1, a0, bo_live_bytes) == 0, "live=%lld bytes=%lld", (long long)D(a1, a0, bo_live),
         (long long)D(a1, a0, bo_live_bytes));
   CHECK(D(a1, a0, dmem_allocs) == 40 && D(a1, a0, dmem_frees) == 40, "allocs=%lld frees=%lld", (long long)D(a1, a0, dmem_allocs),
         (long long)D(a1, a0, dmem_frees));
   CHECK(D(a1, a0, imports) == 0 && D(a1, a0, gpu_grants) == 0, "imports=%lld grants=%lld", (long long)D(a1, a0, imports),
         (long long)D(a1, a0, gpu_grants));

   /* ---- B: host-pointer imports ---------------------------------------------------------------------------------------------- */
   if (have_host && vkGetMemoryHostPointerPropertiesEXT) {
      const int imports = 6;
      const size_t isize = 128 * 1024;
      printf("B: %d host-pointer imports of %zu bytes (ps5wl_venus_gpu_granted: %s)\n", imports, isize, mode);
      struct ps5wl_radv_pmem b0 = snap();
      for (int i = 0; i < imports; i++) {
         void *p = mmap(NULL, isize + 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
         void *aligned = (void *)(((uintptr_t)p + 65535) & ~(uintptr_t)65535);
         VkMemoryHostPointerPropertiesEXT hp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
         VKOK(vkGetMemoryHostPointerPropertiesEXT(device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, aligned, &hp));
         VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                                 .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                                 .pHostPointer = aligned};
         VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = isize,
                                     .memoryTypeIndex = find_type(&mp, hp.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)};
         VkDeviceMemory m;
         VKOK(vkAllocateMemory(device, &mai, NULL, &m));
         vkFreeMemory(device, m, NULL);
         munmap(p, isize + 65536);
      }
      struct ps5wl_radv_pmem b1 = snap();
      CHECK(D(b1, b0, imports) == imports, "imports=%lld", (long long)D(b1, b0, imports));
      CHECK(D(b1, b0, import_bytes) == (int64_t)(imports * isize), "import_bytes=%lld", (long long)D(b1, b0, import_bytes));
      CHECK(D(b1, b0, bo_creates) == 0 && D(b1, b0, bo_destroys) == 0 && D(b1, b0, dmem_allocs) == 0 && D(b1, b0, dmem_frees) == 0,
            "an import is not a created BO (creates=%lld destroys=%lld dmem=%lld/%lld)", (long long)D(b1, b0, bo_creates),
            (long long)D(b1, b0, bo_destroys), (long long)D(b1, b0, dmem_allocs), (long long)D(b1, b0, dmem_frees));
      if (!strcmp(mode, "one")) {
         CHECK(D(b1, b0, gpu_grants_skipped) == imports, "skipped=%lld", (long long)D(b1, b0, gpu_grants_skipped));
         CHECK(D(b1, b0, gpu_grants) == 0 && D(b1, b0, gpu_grant_bytes) == 0, "a pool-granted range is not granted again (grants=%lld)",
               (long long)D(b1, b0, gpu_grants));
      } else {
         CHECK(D(b1, b0, gpu_grants_skipped) == 0, "skipped=%lld", (long long)D(b1, b0, gpu_grants_skipped));
         CHECK(D(b1, b0, gpu_grants) == imports && D(b1, b0, gpu_grant_bytes) == (int64_t)(imports * isize),
               "grants=%lld bytes=%lld", (long long)D(b1, b0, gpu_grants), (long long)D(b1, b0, gpu_grant_bytes));
      }
      CHECK(D(b1, b0, gpu_grant_failed) == 0 && b1.gpu_revokes == 0, "failed=%lld revokes=%llu", (long long)D(b1, b0, gpu_grant_failed),
            (unsigned long long)b1.gpu_revokes);
   } else {
      printf("B: SKIPPED (the model has no VK_EXT_external_memory_host)\n");
      failures++;
   }

   /* ---- C: command buffers: chunks, submissions, the dedicated range --------------------------------------------------------- */
   printf("C: command buffer record / submit / reset\n");
   /* a compute pipeline of an empty shader: what the recorded dispatches run (created before this section's baselines; RADV splits a
    * long stream only before a draw or dispatch) */
   static const uint32_t spv[] = {0x07230203, 0x00010000, 0, 5, 0,            /* header, bound 5 */
                                  0x00020011, 1,                              /* OpCapability Shader */
                                  0x0003000E, 0, 1,                           /* OpMemoryModel Logical GLSL450 */
                                  0x0005000F, 5, 1, 0x6e69616d, 0,            /* OpEntryPoint GLCompute %1 "main" */
                                  0x00060010, 1, 17, 1, 1, 1,                 /* OpExecutionMode %1 LocalSize 1 1 1 */
                                  0x00020013, 2,                              /* %2 = OpTypeVoid */
                                  0x00030021, 3, 2,                           /* %3 = OpTypeFunction %2 */
                                  0x00050036, 2, 1, 0, 3,                     /* %1 = OpFunction %2 None %3 */
                                  0x000200F8, 4, 0x000100FD, 0x00010038};     /* %4 = OpLabel; OpReturn; OpFunctionEnd */
   VkShaderModuleCreateInfo smci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(spv), .pCode = spv};
   VkShaderModule sm;
   VKOK(vkCreateShaderModule(device, &smci, NULL, &sm));
   VkPipelineLayoutCreateInfo plci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
   VkPipelineLayout pl;
   VKOK(vkCreatePipelineLayout(device, &plci, NULL, &pl));
   VkComputePipelineCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main"},
                                      .layout = pl};
   VkPipeline pipe;
   VKOK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpi, NULL, &pipe));
   VkCommandPoolCreateInfo cpci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = 0};
   VkCommandPool pool;
   VKOK(vkCreateCommandPool(device, &cpci, NULL, &pool));
   VkCommandBufferAllocateInfo cbai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                       .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   struct ps5wl_radv_pmem c0 = snap();
   VkCommandBuffer cb;
   VKOK(vkAllocateCommandBuffers(device, &cbai, &cb));
   struct ps5wl_radv_pmem c1 = snap();
   CHECK(D(c1, c0, cs_chunk_allocs) >= 1 && D(c1, c0, cs_chunk_live_bytes) >= 20 * 1024 * 4, "allocs=%lld live=%lld",
         (long long)D(c1, c0, cs_chunk_allocs), (long long)D(c1, c0, cs_chunk_live_bytes));

   VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   VKOK(vkBeginCommandBuffer(cb, &bi));
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
   /* record dispatches until the stream has grown past one chunk (80 KiB -> 160 KiB ...) */
   unsigned fills = 0;
   while (D(snap(), c1, cs_chunk_allocs) < 2 && fills < 100000) {
      for (int i = 0; i < 64; i++, fills++)
         vkCmdDispatch(cb, 1, 1, 1);
   }
   VKOK(vkEndCommandBuffer(cb));
   struct ps5wl_radv_pmem c2 = snap();
   CHECK(D(c2, c1, cs_chunk_allocs) >= 1, "a stream that outgrew its first chunk allocated more (%lld after %u fills)",
         (long long)D(c2, c1, cs_chunk_allocs), fills);
   uint64_t grown = (uint64_t)D(c2, c1, cs_chunk_live_bytes);
   CHECK(grown >= 40960u * 4, "the grown chunk is 160 KiB (live +%llu)", (unsigned long long)grown);

   struct ps5wl_radv_pmem c3a = snap();
   VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
   const int submits = 5;
   for (int i = 0; i < submits; i++)
      VKOK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
   VKOK(vkQueueWaitIdle(queue));
   struct ps5wl_radv_pmem c3 = snap();
   CHECK(D(c3, c3a, submissions) == submits, "submissions=%lld", (long long)D(c3, c3a, submissions));
   CHECK(D(c3, c3a, submission_dedicated) == 0, "a small stream goes through the ring (dedicated=%lld)", (long long)D(c3, c3a, submission_dedicated));

   struct ps5wl_radv_pmem c4a = snap();
   VKOK(vkResetCommandBuffer(cb, 0));
   struct ps5wl_radv_pmem c4 = snap();
   CHECK(D(c4, c4a, cs_chunk_frees) >= 1, "reset frees the finished chunks (frees=%lld)", (long long)D(c4, c4a, cs_chunk_frees));
   CHECK(D(c4, c4a, cs_chunk_live_bytes) < 0, "live bytes fall (%lld)", (long long)D(c4, c4a, cs_chunk_live_bytes));

   /* a stream over RING_WORDS/2 words (8 MiB) takes a dedicated direct-memory range */
   VKOK(vkBeginCommandBuffer(cb, &bi));
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
   struct ps5wl_radv_pmem big0 = snap();
   fills = 0;
   while (D(snap(), big0, cs_chunk_live_bytes) < 14 * 1024 * 1024 && fills < 4000000) {
      for (int i = 0; i < 256; i++, fills++)
         vkCmdDispatch(cb, 1, 1, 1);
   }
   VKOK(vkEndCommandBuffer(cb));
   struct ps5wl_radv_pmem big1 = snap();
   VKOK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
   VKOK(vkQueueWaitIdle(queue));
   struct ps5wl_radv_pmem big2 = snap();
   printf("   %u fills, stream chunks %lld bytes\n", fills, (long long)D(big1, big0, cs_chunk_live_bytes));
   CHECK(D(big2, big1, submissions) == 1, "submissions=%lld", (long long)D(big2, big1, submissions));
   CHECK(D(big2, big1, submission_dedicated) == 1, "dedicated=%lld", (long long)D(big2, big1, submission_dedicated));
   CHECK(D(big2, big1, dmem_allocs) == 1, "the dedicated range is one direct-memory allocation (allocs=%lld)", (long long)D(big2, big1, dmem_allocs));
   /* the dedicated range is freed when the queue retires its record: at the next claim */
   VKOK(vkResetCommandBuffer(cb, 0));
   VKOK(vkBeginCommandBuffer(cb, &bi));
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
   vkCmdDispatch(cb, 1, 1, 1);
   VKOK(vkEndCommandBuffer(cb));
   VKOK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
   VKOK(vkQueueWaitIdle(queue));
   struct ps5wl_radv_pmem big3 = snap();
   CHECK(D(big3, big1, dmem_frees) == 1, "the retired dedicated range was released (frees=%lld)", (long long)D(big3, big1, dmem_frees));

   vkDestroyCommandPool(device, pool, NULL);
   vkDestroyPipeline(device, pipe, NULL);
   vkDestroyPipelineLayout(device, pl, NULL);
   vkDestroyShaderModule(device, sm, NULL);

   /* ---- teardown ------------------------------------------------------------------------------------------------------------- */
   printf("D: device and instance teardown\n");
   VKOK(vkDeviceWaitIdle(device));
   vkDestroyDevice(device, NULL);
   vkDestroyInstance(instance, NULL);
   struct ps5wl_radv_pmem e = snap();
   printf("   end: bo %llu/%llu live=%llu bytes=%llu | dmem %llu/%llu | cs %llu/%llu live=%llu | submissions=%llu dedicated=%llu | grants=%llu "
          "bytes=%llu failed=%llu skipped=%llu revokes=%llu | imports=%llu\n",
          (unsigned long long)e.bo_creates, (unsigned long long)e.bo_destroys, (unsigned long long)e.bo_live,
          (unsigned long long)e.bo_live_bytes, (unsigned long long)e.dmem_allocs, (unsigned long long)e.dmem_frees,
          (unsigned long long)e.cs_chunk_allocs, (unsigned long long)e.cs_chunk_frees, (unsigned long long)e.cs_chunk_live_bytes,
          (unsigned long long)e.submissions, (unsigned long long)e.submission_dedicated, (unsigned long long)e.gpu_grants,
          (unsigned long long)e.gpu_grant_bytes, (unsigned long long)e.gpu_grant_failed, (unsigned long long)e.gpu_grants_skipped,
          (unsigned long long)e.gpu_revokes, (unsigned long long)e.imports);
   CHECK(e.bo_creates == e.bo_destroys && e.bo_live == 0 && e.bo_live_bytes == 0, "creates=%llu destroys=%llu live=%llu bytes=%llu",
         (unsigned long long)e.bo_creates, (unsigned long long)e.bo_destroys, (unsigned long long)e.bo_live,
         (unsigned long long)e.bo_live_bytes);
   /* the process-wide queue (16 MiB ring + 16 KiB marker) is never given back */
   CHECK(e.dmem_allocs - e.dmem_frees == 2, "allocs=%llu frees=%llu (only the queue's ring and marker stay)", (unsigned long long)e.dmem_allocs,
         (unsigned long long)e.dmem_frees);
   CHECK(e.cs_chunk_allocs == e.cs_chunk_frees && e.cs_chunk_live_bytes == 0, "allocs=%llu frees=%llu live=%llu",
         (unsigned long long)e.cs_chunk_allocs, (unsigned long long)e.cs_chunk_frees, (unsigned long long)e.cs_chunk_live_bytes);
   int64_t (*budget_live)(void) = (int64_t(*)(void))dlsym(RTLD_DEFAULT, "ps5wl_test_budget_live");
   CHECK(budget_live && budget_live() == 0, "the budget shim holds %lld bytes after teardown", budget_live ? (long long)budget_live() : -1LL);
   unsigned (*granted_calls)(void) = (unsigned (*)(void))dlsym(RTLD_DEFAULT, "ps5wl_test_granted_calls");
   if (!strcmp(mode, "absent"))
      CHECK(!granted_calls, "no shim is loaded in absent mode");
   else
      CHECK(granted_calls && granted_calls() == 6, "the lookup was called once per import (%u)", granted_calls ? granted_calls() : 0);
   CHECK(e.gpu_revokes == 0 && e.cs_chunk_reuses == 0 && e.cs_spare_bytes == 0, "revokes=%llu reuses=%llu spare=%llu",
         (unsigned long long)e.gpu_revokes, (unsigned long long)e.cs_chunk_reuses, (unsigned long long)e.cs_spare_bytes);

   if (failures) {
      printf("RADV_PMEM_COUNTERS FAIL (%s): %d check(s) failed\n", mode, failures);
      return 1;
   }
   printf("RADV_PMEM_COUNTERS PASS (%s)\n", mode);
   return 0;
}
