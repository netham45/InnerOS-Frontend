/* Creates the pipelines of a SPIR-V corpus on a RADV host-model library and writes the pipeline cache's data: the compiled shader binaries as RADV
 * caches them. Driven by radv-cache-id-corpus.py, which compares the dumps of two builds.
 *
 *   radv-cache-id-corpus LIBVULKAN_RADEON.so MANIFEST OUT.cache OUT.log
 *
 * MANIFEST lines: "G name stage.spv..." (a graphics pipeline of those stages) or "C name comp.spv". The pipeline layout, the vertex input and the colour
 * attachments are made from the shaders' own interface (SPIRV-Reflect), so any shader compiles without the application that wrote it. */
#define _GNU_SOURCE
#define VK_NO_PROTOTYPES
#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#include "spirv_reflect.h"

#define CHECK(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) { fprintf(stderr, "%s: VkResult=%d\n", #call, r_); exit(2); } } while (0)

static PFN_vkGetInstanceProcAddr get_instance_proc;
static PFN_vkGetDeviceProcAddr get_device_proc;
static VkDevice device;
static VkPipelineCache cache;
static PFN_vkCreateShaderModule create_shader_module;
static PFN_vkDestroyShaderModule destroy_shader_module;
static PFN_vkCreateDescriptorSetLayout create_set_layout;
static PFN_vkDestroyDescriptorSetLayout destroy_set_layout;
static PFN_vkCreatePipelineLayout create_pipeline_layout;
static PFN_vkDestroyPipelineLayout destroy_pipeline_layout;
static PFN_vkCreateGraphicsPipelines create_graphics;
static PFN_vkCreateComputePipelines create_compute;
static PFN_vkDestroyPipeline destroy_pipeline;

#define MAX_STAGES 5
#define MAX_SETS 8
#define MAX_BINDINGS 64

struct shader {
   void *code;
   size_t size;
   SpvReflectShaderModule reflect;
   VkShaderModule module;
};

static void *
read_file(const char *path, size_t *size)
{
   FILE *f = fopen(path, "rb");
   if (!f)
      return NULL;
   fseek(f, 0, SEEK_END);
   *size = ftell(f);
   rewind(f);
   void *data = malloc(*size);
   if (fread(data, 1, *size, f) != *size) {
      free(data);
      data = NULL;
   }
   fclose(f);
   return data;
}

/* A format class of a fragment output: the attachment gets a format of the same numeric type. */
static VkFormat
attachment_format(SpvReflectFormat format)
{
   switch ((int)format) {
   case 98: case 101: case 104: case 107:
      return VK_FORMAT_R32G32B32A32_UINT;
   case 99: case 102: case 105: case 108:
      return VK_FORMAT_R32G32B32A32_SINT;
   default:
      return VK_FORMAT_R16G16B16A16_SFLOAT;
   }
}

static int
load_shaders(char **files, unsigned count, struct shader *shaders)
{
   for (unsigned i = 0; i < count; i++) {
      struct shader *s = &shaders[i];
      s->code = read_file(files[i], &s->size);
      if (!s->code || spvReflectCreateShaderModule(s->size, s->code, &s->reflect) != SPV_REFLECT_RESULT_SUCCESS)
         return -1;
      const VkShaderModuleCreateInfo info = {
         .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
         .codeSize = s->size,
         .pCode = s->code,
      };
      if (create_shader_module(device, &info, NULL, &s->module) != VK_SUCCESS)
         return -1;
   }
   return 0;
}

static VkPipelineLayout
make_layout(struct shader *shaders, unsigned count, VkDescriptorSetLayout *set_layouts, unsigned *num_sets, int *skip)
{
   VkDescriptorSetLayoutBinding bindings[MAX_SETS][MAX_BINDINGS];
   unsigned counts[MAX_SETS] = {0};
   uint32_t push_size = 0;
   unsigned max_set = 0;
   bool any = false;

   *skip = 0;
   for (unsigned i = 0; i < count; i++) {
      uint32_t n = 0;
      spvReflectEnumerateDescriptorBindings(&shaders[i].reflect, &n, NULL);
      SpvReflectDescriptorBinding **list = calloc(n ? n : 1, sizeof(*list));
      spvReflectEnumerateDescriptorBindings(&shaders[i].reflect, &n, list);
      for (uint32_t b = 0; b < n; b++) {
         SpvReflectDescriptorBinding *d = list[b];
         uint32_t array = 1;
         for (uint32_t k = 0; k < d->array.dims_count; k++)
            array *= d->array.dims[k];
         if (d->set >= MAX_SETS || array == 0 || array > 1024 || (int)d->descriptor_type > 10) {
            *skip = 1; /* runtime arrays, ray tracing: not a case of this corpus */
            continue;
         }
         unsigned slot = counts[d->set];
         unsigned existing = slot;
         for (unsigned e = 0; e < slot; e++)
            if (bindings[d->set][e].binding == d->binding)
               existing = e;
         if (existing == slot) {
            if (slot == MAX_BINDINGS) {
               *skip = 1;
               continue;
            }
            counts[d->set]++;
            bindings[d->set][slot] = (VkDescriptorSetLayoutBinding){
               .binding = d->binding,
               .descriptorType = (VkDescriptorType)d->descriptor_type,
               .descriptorCount = array,
               .stageFlags = VK_SHADER_STAGE_ALL,
            };
         }
         if (d->set + 1 > max_set)
            max_set = d->set + 1;
         any = true;
      }
      free(list);
      n = 0;
      spvReflectEnumeratePushConstantBlocks(&shaders[i].reflect, &n, NULL);
      SpvReflectBlockVariable **blocks = calloc(n ? n : 1, sizeof(*blocks));
      spvReflectEnumeratePushConstantBlocks(&shaders[i].reflect, &n, blocks);
      for (uint32_t b = 0; b < n; b++) {
         uint32_t end = blocks[b]->offset + blocks[b]->size;
         if (blocks[b]->padded_size > blocks[b]->size)
            end = blocks[b]->offset + blocks[b]->padded_size;
         if (end > push_size)
            push_size = end;
      }
      free(blocks);
   }
   (void)any;
   if (push_size > 128)
      push_size = 128;
   *num_sets = max_set;
   for (unsigned s = 0; s < max_set; s++) {
      const VkDescriptorSetLayoutCreateInfo info = {
         .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
         .bindingCount = counts[s],
         .pBindings = bindings[s],
      };
      CHECK(create_set_layout(device, &info, NULL, &set_layouts[s]));
   }
   const VkPushConstantRange range = {VK_SHADER_STAGE_ALL, 0, (push_size + 3) & ~3u};
   const VkPipelineLayoutCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = max_set,
      .pSetLayouts = set_layouts,
      .pushConstantRangeCount = push_size ? 1 : 0,
      .pPushConstantRanges = &range,
   };
   VkPipelineLayout layout;
   CHECK(create_pipeline_layout(device, &info, NULL, &layout));
   return layout;
}

static VkResult
make_pipeline(char type, char **files, unsigned count, FILE *log, const char *name)
{
   struct shader shaders[MAX_STAGES] = {0};
   VkDescriptorSetLayout set_layouts[MAX_SETS] = {0};
   unsigned num_sets = 0;
   int skip = 0;
   VkResult result = VK_ERROR_INITIALIZATION_FAILED;
   VkPipeline pipeline = VK_NULL_HANDLE;

   if (count > MAX_STAGES || load_shaders(files, count, shaders)) {
      fprintf(log, "%s skipped (shader load)\n", name);
      goto done;
   }
   VkPipelineLayout layout = make_layout(shaders, count, set_layouts, &num_sets, &skip);
   if (skip) {
      fprintf(log, "%s skipped (interface)\n", name);
      destroy_pipeline_layout(device, layout, NULL);
      goto cleanup_sets;
   }

   if (type == 'C') {
      const VkComputePipelineCreateInfo info = {
         .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
         .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, shaders[0].module, "main", NULL},
         .layout = layout,
      };
      result = create_compute(device, cache, 1, &info, NULL, &pipeline);
   } else {
      VkPipelineShaderStageCreateInfo stages[MAX_STAGES];
      VkVertexInputBindingDescription bindings[32];
      VkVertexInputAttributeDescription attributes[32];
      VkPipelineColorBlendAttachmentState blend[8];
      VkFormat color_formats[8];
      unsigned num_bindings = 0, num_colors = 0;
      bool tess = false;

      for (unsigned i = 0; i < count; i++) {
         VkShaderStageFlagBits stage = (VkShaderStageFlagBits)shaders[i].reflect.shader_stage;
         stages[i] = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, stage,
                                                       shaders[i].module, "main", NULL};
         if (stage == VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT || stage == VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT)
            tess = true;
         uint32_t n = 0;
         spvReflectEnumerateInputVariables(&shaders[i].reflect, &n, NULL);
         SpvReflectInterfaceVariable **in = calloc(n ? n : 1, sizeof(*in));
         spvReflectEnumerateInputVariables(&shaders[i].reflect, &n, in);
         for (uint32_t v = 0; stage == VK_SHADER_STAGE_VERTEX_BIT && v < n; v++) {
            if ((in[v]->decoration_flags & SPV_REFLECT_DECORATION_BUILT_IN) || num_bindings == 32)
               continue;
            bindings[num_bindings] = (VkVertexInputBindingDescription){num_bindings, 64, VK_VERTEX_INPUT_RATE_VERTEX};
            attributes[num_bindings] = (VkVertexInputAttributeDescription){in[v]->location, num_bindings, (VkFormat)in[v]->format, 0};
            num_bindings++;
         }
         free(in);
         n = 0;
         spvReflectEnumerateOutputVariables(&shaders[i].reflect, &n, NULL);
         SpvReflectInterfaceVariable **out = calloc(n ? n : 1, sizeof(*out));
         spvReflectEnumerateOutputVariables(&shaders[i].reflect, &n, out);
         for (uint32_t v = 0; stage == VK_SHADER_STAGE_FRAGMENT_BIT && v < n; v++) {
            if ((out[v]->decoration_flags & SPV_REFLECT_DECORATION_BUILT_IN) || out[v]->location >= 8)
               continue;
            if (out[v]->location + 1 > num_colors)
               num_colors = out[v]->location + 1;
         }
         for (unsigned c = 0; c < 8; c++)
            color_formats[c] = VK_FORMAT_UNDEFINED;
         for (uint32_t v = 0; stage == VK_SHADER_STAGE_FRAGMENT_BIT && v < n; v++) {
            if (!(out[v]->decoration_flags & SPV_REFLECT_DECORATION_BUILT_IN) && out[v]->location < 8)
               color_formats[out[v]->location] = attachment_format(out[v]->format);
         }
         free(out);
      }
      for (unsigned c = 0; c < num_colors; c++) {
         blend[c] = (VkPipelineColorBlendAttachmentState){.colorWriteMask = 0xf};
         if (color_formats[c] == VK_FORMAT_UNDEFINED)
            color_formats[c] = VK_FORMAT_R16G16B16A16_SFLOAT;
      }

      const VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, NULL, 0, num_bindings,
                                                       bindings, num_bindings, attributes};
      const VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0,
                                                         tess ? VK_PRIMITIVE_TOPOLOGY_PATCH_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
      const VkPipelineTessellationStateCreateInfo ts = {VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO, NULL, 0, 3};
      const VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL};
      const VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, NULL, 0, VK_FALSE, VK_FALSE,
                                                         VK_POLYGON_MODE_FILL, VK_CULL_MODE_BACK_BIT, VK_FRONT_FACE_COUNTER_CLOCKWISE, VK_FALSE,
                                                         0, 0, 0, 1.0f};
      const VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0,
                                                       VK_SAMPLE_COUNT_1_BIT};
      const VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, NULL, 0, VK_TRUE, VK_TRUE,
                                                        VK_COMPARE_OP_LESS_OR_EQUAL};
      const VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, VK_FALSE, 0,
                                                      num_colors, blend};
      const VkDynamicState dynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
      const VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 2, dynamic};
      const VkPipelineRenderingCreateInfo rendering = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, NULL, 0, num_colors, color_formats,
                                                       VK_FORMAT_D32_SFLOAT, VK_FORMAT_UNDEFINED};
      const VkGraphicsPipelineCreateInfo info = {
         .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
         .pNext = &rendering,
         .stageCount = count,
         .pStages = stages,
         .pVertexInputState = &vi,
         .pInputAssemblyState = &ia,
         .pTessellationState = tess ? &ts : NULL,
         .pViewportState = &vp,
         .pRasterizationState = &rs,
         .pMultisampleState = &ms,
         .pDepthStencilState = &ds,
         .pColorBlendState = &cb,
         .pDynamicState = &dy,
         .layout = layout,
      };
      result = create_graphics(device, cache, 1, &info, NULL, &pipeline);
   }
   fprintf(log, "%s %d\n", name, result);
   if (pipeline)
      destroy_pipeline(device, pipeline, NULL);
   destroy_pipeline_layout(device, layout, NULL);
cleanup_sets:
   for (unsigned s = 0; s < num_sets; s++)
      destroy_set_layout(device, set_layouts[s], NULL);
done:
   for (unsigned i = 0; i < count; i++) {
      if (shaders[i].module)
         destroy_shader_module(device, shaders[i].module, NULL);
      if (shaders[i].code)
         spvReflectDestroyShaderModule(&shaders[i].reflect);
      free(shaders[i].code);
   }
   return result;
}

int
main(int argc, char **argv)
{
   if (argc != 5) {
      fprintf(stderr, "usage: %s LIB MANIFEST OUT.cache OUT.log\n", argv[0]);
      return 2;
   }
   void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   if (!lib) {
      fprintf(stderr, "dlopen: %s\n", dlerror());
      return 2;
   }
   get_instance_proc = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr");
   PFN_vkCreateInstance create_instance = (PFN_vkCreateInstance)get_instance_proc(NULL, "vkCreateInstance");
   const VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "corpus", 1, "corpus", 1, VK_API_VERSION_1_3};
   const VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app};
   VkInstance instance;
   CHECK(create_instance(&ici, NULL, &instance));
   PFN_vkEnumeratePhysicalDevices enumerate = (PFN_vkEnumeratePhysicalDevices)get_instance_proc(instance, "vkEnumeratePhysicalDevices");
   uint32_t n = 1;
   VkPhysicalDevice physical;
   VkResult r = enumerate(instance, &n, &physical);
   if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || !n) {
      fprintf(stderr, "no physical device\n");
      return 2;
   }
   PFN_vkGetPhysicalDeviceFeatures2 get_features = (PFN_vkGetPhysicalDeviceFeatures2)get_instance_proc(instance, "vkGetPhysicalDeviceFeatures2");
   VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
   VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
   VkPhysicalDeviceVulkan11Features f11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &f12};
   VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f11};
   get_features(physical, &f2);
   const float priority = 1.0f;
   const VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &priority};
   const VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2, 0, 1, &qci};
   PFN_vkCreateDevice create_device = (PFN_vkCreateDevice)get_instance_proc(instance, "vkCreateDevice");
   CHECK(create_device(physical, &dci, NULL, &device));
   get_device_proc = (PFN_vkGetDeviceProcAddr)get_instance_proc(instance, "vkGetDeviceProcAddr");
#define DEV(var, name) var = (PFN_vk##name)get_device_proc(device, "vk" #name)
   DEV(create_shader_module, CreateShaderModule);
   DEV(destroy_shader_module, DestroyShaderModule);
   DEV(create_set_layout, CreateDescriptorSetLayout);
   DEV(destroy_set_layout, DestroyDescriptorSetLayout);
   DEV(create_pipeline_layout, CreatePipelineLayout);
   DEV(destroy_pipeline_layout, DestroyPipelineLayout);
   DEV(create_graphics, CreateGraphicsPipelines);
   DEV(create_compute, CreateComputePipelines);
   DEV(destroy_pipeline, DestroyPipeline);
   PFN_vkCreatePipelineCache create_cache = (PFN_vkCreatePipelineCache)get_device_proc(device, "vkCreatePipelineCache");
   PFN_vkGetPipelineCacheData get_cache_data = (PFN_vkGetPipelineCacheData)get_device_proc(device, "vkGetPipelineCacheData");
   const VkPipelineCacheCreateInfo pci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
   CHECK(create_cache(device, &pci, NULL, &cache));

   FILE *manifest = fopen(argv[2], "r"), *log = fopen(argv[4], "w");
   if (log)
      setvbuf(log, NULL, _IOLBF, 0);
   if (!manifest || !log) {
      fprintf(stderr, "cannot open manifest or log\n");
      return 2;
   }
   char line[4096];
   unsigned total = 0, ok = 0;
   while (fgets(line, sizeof(line), manifest)) {
      char *tokens[16];
      unsigned count = 0;
      for (char *t = strtok(line, " \t\r\n"); t && count < 16; t = strtok(NULL, " \t\r\n"))
         tokens[count++] = t;
      if (count < 3)
         continue;
      total++;
      if (make_pipeline(tokens[0][0], tokens + 2, count - 2, log, tokens[1]) == VK_SUCCESS)
         ok++;
   }
   fclose(log);
   size_t size = 0;
   CHECK(get_cache_data(device, cache, &size, NULL));
   void *data = malloc(size);
   CHECK(get_cache_data(device, cache, &size, data));
   FILE *out = fopen(argv[3], "wb");
   fwrite(data, 1, size, out);
   fclose(out);
   printf("pipelines %u created %u cache %zu bytes\n", total, ok, size);
   return 0;
}
