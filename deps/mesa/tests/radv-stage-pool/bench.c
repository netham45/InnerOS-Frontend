/* SPDX-License-Identifier: MIT */
/* Host benchmark and equivalence check for the RADV stage pool (Mesa patch 0130, src/amd/vulkan/radv_ps5_stage_pool.{c,h}).
 *
 * Runs the REAL RADV (this tree's libvulkan_radeon.so, ACO) on a Linux host with Mesa's AMDGPU noop DRM shim (device "navi10": the same GFX10.1 generation as the console's GFX1013), so
 * vkCreateGraphicsPipelines compiles for real (SPIR-V -> NIR -> ACO) and nothing executes.  The shaders are ue_surface.vert / ue_surface.frag (a skinned, wind-animated vertex shader and a PBR
 * pixel shader with parallax, PCF shadows and a GGX light loop, 3 render targets); every pipeline is a distinct compile (the specialization constants change with the variant number).
 *
 *   bench seq  <count> [first]        one thread creates <count> pipelines one after the other; prints the per-pipeline wall and the thread's CPU
 *   bench conc <threads> <seconds> [burn]
 *                                     <threads> threads create pipelines for <seconds>; [burn] spinning threads occupy CPUs; prints the rate, latency percentiles and a 1 ms probe thread's wake delay
 *   bench verify <count>              creates <count> pipelines with the executable statistics/ISA captured and prints one hash of the ISA of every stage per variant
 *
 * Environment: PS5WL_RADV_STAGE_WORKERS, PS5WL_RADV_COMPILE_CAP (the pool), VK_DRIVER_FILES, LD_PRELOAD=libamdgpu_noop_drm_shim.so, AMDGPU_GPU_ID=navi10 (see run.sh).
 *   cc -O2 -Wall -Wextra -o bench bench.c -lvulkan -lpthread */
#define _GNU_SOURCE
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vulkan/vulkan.h>

#define CHECK(x)                                                                                                                                     \
   do {                                                                                                                                              \
      VkResult r_ = (x);                                                                                                                             \
      if (r_ != VK_SUCCESS) {                                                                                                                        \
         fprintf(stderr, "%s:%d %s = %d\n", __FILE__, __LINE__, #x, r_);                                                                             \
         exit(2);                                                                                                                                    \
      }                                                                                                                                              \
   } while (0)

static VkInstance instance;
static VkPhysicalDevice phys;
static VkDevice dev;
static VkShaderModule vs_mod, fs_mod;
static VkPipelineLayout layout;
static PFN_vkGetPipelineExecutablePropertiesKHR get_props;
static PFN_vkGetPipelineExecutableInternalRepresentationsKHR get_irs;

static uint64_t
now_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static uint64_t
thread_cpu_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static uint64_t
process_cpu_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static VkShaderModule
load_module(const char *path)
{
   FILE *f = fopen(path, "rb");
   if (!f) {
      perror(path);
      exit(2);
   }
   fseek(f, 0, SEEK_END);
   long size = ftell(f);
   fseek(f, 0, SEEK_SET);
   uint32_t *code = malloc(size);
   if (fread(code, 1, size, f) != (size_t)size)
      exit(2);
   fclose(f);
   VkShaderModuleCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = code};
   VkShaderModule m;
   CHECK(vkCreateShaderModule(dev, &info, NULL, &m));
   free(code);
   return m;
}

static void
setup(const char *dir)
{
   VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
   VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
   CHECK(vkCreateInstance(&ici, NULL, &instance));
   uint32_t n = 0;
   CHECK(vkEnumeratePhysicalDevices(instance, &n, NULL));
   if (!n) {
      fprintf(stderr, "no Vulkan device (is the noop shim preloaded?)\n");
      exit(2);
   }
   VkPhysicalDevice devs[8];
   n = n > 8 ? 8 : n;
   CHECK(vkEnumeratePhysicalDevices(instance, &n, devs));
   phys = devs[0];
   VkPhysicalDeviceProperties props;
   vkGetPhysicalDeviceProperties(phys, &props);
   fprintf(stderr, "device: %s\n", props.deviceName);

   float prio = 1.0f;
   VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &prio};
   VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .dynamicRendering = VK_TRUE};
   VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR fexe = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR, .pNext = &f13, .pipelineExecutableInfo = VK_TRUE};
   const char *exts[] = {VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME};
   VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &fexe, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
                             .enabledExtensionCount = 1, .ppEnabledExtensionNames = exts};
   CHECK(vkCreateDevice(phys, &dci, NULL, &dev));
   get_props = (PFN_vkGetPipelineExecutablePropertiesKHR)vkGetDeviceProcAddr(dev, "vkGetPipelineExecutablePropertiesKHR");
   get_irs = (PFN_vkGetPipelineExecutableInternalRepresentationsKHR)vkGetDeviceProcAddr(dev, "vkGetPipelineExecutableInternalRepresentationsKHR");

   char path[512];
   snprintf(path, sizeof(path), "%s/vs.spv", dir);
   vs_mod = load_module(path);
   snprintf(path, sizeof(path), "%s/fs.spv", dir);
   fs_mod = load_module(path);

   VkDescriptorSetLayoutBinding b[4] = {
      {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_VERTEX_BIT},
      {.binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 8, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT},
      {.binding = 2, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT},
      {.binding = 3, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT},
   };
   VkDescriptorSetLayoutCreateInfo dsl = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 4, .pBindings = b};
   VkDescriptorSetLayout set_layout;
   CHECK(vkCreateDescriptorSetLayout(dev, &dsl, NULL, &set_layout));
   VkPipelineLayoutCreateInfo plci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &set_layout};
   CHECK(vkCreatePipelineLayout(dev, &plci, NULL, &layout));
}

static _Atomic uint64_t stage_vs_ns, stage_fs_ns; /* the stages' creation feedback, summed over every create */
static atomic_uint created;

/* The only specialization constant of either stage is K (gen_shaders.py): it changes literals, so each variant is a distinct full compile. */
static VkPipeline
make_pipeline(unsigned v, bool capture)
{
   struct { float k; } vspec = {1.0f + 0.001f * (float)v};
   struct { float k; } fspec = {0.9f + 0.0007f * (float)v};
   VkSpecializationMapEntry km = {0, 0, 4};
   VkSpecializationInfo vsi = {1, &km, sizeof(vspec), &vspec}, fsi = {1, &km, sizeof(fspec), &fspec};
   VkPipelineShaderStageCreateInfo st[2] = {
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs_mod, .pName = "main", .pSpecializationInfo = &vsi},
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs_mod, .pName = "main", .pSpecializationInfo = &fsi},
   };
   VkVertexInputBindingDescription bind = {0, 96, VK_VERTEX_INPUT_RATE_VERTEX};
   VkVertexInputAttributeDescription attr[8] = {
      {0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0},    {1, 0, VK_FORMAT_R32G32B32_SFLOAT, 12}, {2, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 24}, {3, 0, VK_FORMAT_R32G32_SFLOAT, 40},
      {4, 0, VK_FORMAT_R32G32_SFLOAT, 48},      {5, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 56}, {6, 0, VK_FORMAT_R16G16B16A16_UINT, 72}, {7, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 80},
   };
   VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &bind,
                                              .vertexAttributeDescriptionCount = 8, .pVertexAttributeDescriptions = attr};
   VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
   VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
   VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_BACK_BIT,
                                                .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f};
   VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
   VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, .depthTestEnable = VK_TRUE, .depthWriteEnable = VK_TRUE,
                                               .depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL};
   VkPipelineColorBlendAttachmentState cba[3];
   for (int i = 0; i < 3; i++)
      cba[i] = (VkPipelineColorBlendAttachmentState){.colorWriteMask = 0xf};
   VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 3, .pAttachments = cba};
   VkDynamicState dyn_states[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
   VkPipelineDynamicStateCreateInfo dyn = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn_states};
   VkFormat colors[3] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_R16G16B16A16_SFLOAT};
   VkPipelineRenderingCreateInfo rend = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 3, .pColorAttachmentFormats = colors,
                                         .depthAttachmentFormat = VK_FORMAT_D32_SFLOAT};
   VkGraphicsPipelineCreateInfo gp = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rend,
                                      .flags = capture ? (VK_PIPELINE_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_KHR | VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR) : 0,
                                      .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
                                      .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dyn, .layout = layout};
   VkPipelineCreationFeedback fb_pipe = {0}, fb_stage[2] = {{0}, {0}};
   VkPipelineCreationFeedbackCreateInfo fbi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO, .pNext = gp.pNext, .pPipelineCreationFeedback = &fb_pipe,
                                               .pipelineStageCreationFeedbackCount = 2, .pPipelineStageCreationFeedbacks = fb_stage};
   gp.pNext = &fbi;
   VkPipeline p;
   CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, NULL, &p));
   atomic_fetch_add(&stage_vs_ns, fb_stage[0].duration);
   atomic_fetch_add(&stage_fs_ns, fb_stage[1].duration);
   atomic_fetch_add(&created, 1);
   return p;
}

static void
report_stages(void)
{
   const unsigned n = atomic_load(&created);
   if (n)
      printf("stage feedback (each stage's own time, summed over its units): vs %.1f ms, fs %.1f ms per pipeline (%u created)\n", atomic_load(&stage_vs_ns) / 1e6 / n,
             atomic_load(&stage_fs_ns) / 1e6 / n, n);
}

static uint64_t
fnv(uint64_t h, const void *data, size_t n)
{
   const unsigned char *p = data;
   for (size_t i = 0; i < n; i++)
      h = (h ^ p[i]) * 0x100000001b3ull;
   return h;
}

/* One hash of every executable's text internal representations (the ISA among them), in executable order. */
static uint64_t
isa_hash(VkPipeline p)
{
   VkPipelineInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, .pipeline = p};
   uint32_t count = 0;
   uint64_t h = 0xcbf29ce484222325ull;
   CHECK(get_props(dev, &pi, &count, NULL));
   for (uint32_t e = 0; e < count; e++) {
      VkPipelineExecutableInfoKHR ei = {.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR, .pipeline = p, .executableIndex = e};
      uint32_t n = 0;
      CHECK(get_irs(dev, &ei, &n, NULL));
      VkPipelineExecutableInternalRepresentationKHR *irs = calloc(n, sizeof(*irs));
      for (uint32_t i = 0; i < n; i++)
         irs[i].sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INTERNAL_REPRESENTATION_KHR;
      CHECK(get_irs(dev, &ei, &n, irs));
      for (uint32_t i = 0; i < n; i++) {
         irs[i].pData = malloc(irs[i].dataSize);
      }
      CHECK(get_irs(dev, &ei, &n, irs));
      for (uint32_t i = 0; i < n; i++) {
         h = fnv(h, irs[i].name, strlen(irs[i].name));
         h = fnv(h, irs[i].pData, irs[i].dataSize);
         free(irs[i].pData);
      }
      free(irs);
   }
   return h;
}

static int
cmp_u64(const void *a, const void *b)
{
   uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
   return x < y ? -1 : x > y;
}

static void
percentiles(const char *what, uint64_t *v, size_t n)
{
   if (!n) {
      printf("%s: none\n", what);
      return;
   }
   qsort(v, n, sizeof(*v), cmp_u64);
   uint64_t sum = 0;
   for (size_t i = 0; i < n; i++)
      sum += v[i];
   printf("%s: n=%zu mean=%.1f p50=%.1f p90=%.1f p99=%.1f max=%.1f ms\n", what, n, sum / 1e6 / n, v[n / 2] / 1e6, v[n * 9 / 10] / 1e6, v[n * 99 / 100] / 1e6, v[n - 1] / 1e6);
}

static atomic_uint next_variant;
static atomic_bool stop;
struct worker {
   uint64_t *lat;
   size_t n, cap;
   uint64_t cpu_ns;
};

static void *
worker_main(void *arg)
{
   struct worker *w = arg;
   const uint64_t cpu0 = thread_cpu_ns();
   while (!atomic_load(&stop)) {
      const unsigned v = atomic_fetch_add(&next_variant, 1);
      const uint64_t t0 = now_ns();
      VkPipeline p = make_pipeline(v, false);
      const uint64_t dt = now_ns() - t0;
      vkDestroyPipeline(dev, p, NULL);
      if (w->n < w->cap)
         w->lat[w->n++] = dt;
   }
   w->cpu_ns = thread_cpu_ns() - cpu0;
   return NULL;
}

static void *
burn_main(void *arg)
{
   (void)arg;
   volatile double x = 1.0;
   while (!atomic_load(&stop))
      x = x * 1.0000001 + 0.1;
   return NULL;
}

struct probe {
   uint64_t *late;
   size_t n, cap;
};

static void *
probe_main(void *arg)
{
   struct probe *p = arg;
   while (!atomic_load(&stop)) {
      struct timespec req = {0, 1000000}, left;
      const uint64_t t0 = now_ns();
      nanosleep(&req, &left);
      const uint64_t dt = now_ns() - t0;
      if (p->n < p->cap)
         p->late[p->n++] = dt > 1000000 ? dt - 1000000 : 0;
   }
   return NULL;
}

int
main(int argc, char **argv)
{
   const char *dir = getenv("BENCH_SPV_DIR") ? getenv("BENCH_SPV_DIR") : ".";
   if (argc < 3) {
      fprintf(stderr, "usage: bench seq <count> [first] | conc <threads> <seconds> [burn] | verify <count>\n");
      return 1;
   }
   setup(dir);
   atexit(report_stages);

   if (!strcmp(argv[1], "seq")) {
      const unsigned count = atoi(argv[2]), first = argc > 3 ? atoi(argv[3]) : 0;
      uint64_t *lat = calloc(count, sizeof(*lat));
      const uint64_t cpu0 = thread_cpu_ns(), proc0 = process_cpu_ns(), t00 = now_ns();
      for (unsigned i = 0; i < count; i++) {
         const uint64_t t0 = now_ns();
         VkPipeline p = make_pipeline(first + i, false);
         lat[i] = now_ns() - t0;
         vkDestroyPipeline(dev, p, NULL);
      }
      const uint64_t wall = now_ns() - t00;
      printf("seq: %u pipelines in %.2f s; caller thread cpu %.2f s, process cpu %.2f s\n", count, wall / 1e9, (thread_cpu_ns() - cpu0) / 1e9, (process_cpu_ns() - proc0) / 1e9);
      percentiles("latency", lat, count);
   } else if (!strcmp(argv[1], "conc")) {
      const unsigned threads = atoi(argv[2]);
      const double seconds = argc > 3 ? atof(argv[3]) : 10.0;
      const unsigned burn = argc > 4 ? atoi(argv[4]) : 0;
      pthread_t *t = calloc(threads + burn + 1, sizeof(*t));
      struct worker *w = calloc(threads, sizeof(*w));
      struct probe probe = {.late = calloc(1 << 20, sizeof(uint64_t)), .cap = 1 << 20};
      for (unsigned i = 0; i < burn; i++)
         pthread_create(&t[threads + i], NULL, burn_main, NULL);
      pthread_create(&t[threads + burn], NULL, probe_main, &probe);
      const uint64_t proc0 = process_cpu_ns(), t00 = now_ns();
      for (unsigned i = 0; i < threads; i++) {
         w[i].cap = 1 << 16;
         w[i].lat = calloc(w[i].cap, sizeof(uint64_t));
         pthread_create(&t[i], NULL, worker_main, &w[i]);
      }
      struct timespec req = {(time_t)seconds, (long)((seconds - (time_t)seconds) * 1e9)};
      nanosleep(&req, NULL);
      atomic_store(&stop, true);
      for (unsigned i = 0; i < threads + burn + 1; i++)
         pthread_join(t[i], NULL);
      const double wall = (now_ns() - t00) / 1e9, proc_cpu = (process_cpu_ns() - proc0) / 1e9;
      size_t total = 0;
      uint64_t cpu = 0;
      for (unsigned i = 0; i < threads; i++) {
         total += w[i].n;
         cpu += w[i].cpu_ns;
      }
      uint64_t *all = calloc(total, sizeof(*all));
      size_t at = 0;
      for (unsigned i = 0; i < threads; i++) {
         memcpy(all + at, w[i].lat, w[i].n * sizeof(uint64_t));
         at += w[i].n;
      }
      printf("conc: %u threads (+%u burn) for %.1f s: %zu pipelines = %.2f/s; creating threads cpu %.1f s (%.2f cores), process cpu %.1f s (%.2f cores incl. burn)\n", threads, burn, wall,
             total, total / wall, cpu / 1e9, cpu / 1e9 / wall, proc_cpu, proc_cpu / wall);
      percentiles("latency", all, total);
      percentiles("probe wake delay (1 ms sleeps)", probe.late, probe.n);
   } else if (!strcmp(argv[1], "verify")) {
      const unsigned count = atoi(argv[2]);
      for (unsigned v = 0; v < count; v++) {
         VkPipeline p = make_pipeline(v, true);
         printf("verify v=%u isa=%016" PRIx64 "\n", v, isa_hash(p));
         vkDestroyPipeline(dev, p, NULL);
      }
   }
   return 0;
}
