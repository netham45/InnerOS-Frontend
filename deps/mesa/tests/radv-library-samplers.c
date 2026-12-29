/* Mesa patch 0224: a pipeline library keeps everything it is linked from, and nothing of the program's memory. The real RADV with the PS5 winsys over its host model;
 * radv-library-samplers.sh builds and runs it.
 *   radv-library-samplers path/to/libvulkan_radeon.so VERT.spv FRAG.spv
 *
 * The program's structures lie in pages of their own. A library is made from them twice from one pipeline cache: the second comes out of the cache, and then RADV keeps the
 * stages and not the compiled shaders. The pages are taken away (any use of them ends the test with signal 11) and the library is linked with link-time optimization. The
 * result must be, byte for byte, what is linked while the pages are still there. Every way to name an embedded sampler, everything that can hang on one, and beside it the
 * shader's code, its name and its specialization constants. */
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
#include <vulkan/vulkan_core.h>

#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s: line %d\n", #cond, __LINE__); _exit(1); } } while (0)
#define CALLS(X) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceFeatures2) X(vkCreateDevice) X(vkDestroyDevice) X(vkCreatePipelineCache) X(vkDestroyPipelineCache) \
    X(vkGetPipelineCacheData) X(vkCreateGraphicsPipelines) X(vkDestroyPipeline) X(vkCreateSamplerYcbcrConversion) X(vkDestroySamplerYcbcrConversion)
#define DECLARE(name) static PFN_##name name;
CALLS(DECLARE)

static VkDevice device;
static VkSamplerYcbcrConversion conversion;
struct code { void *words; size_t bytes; };
static struct code vert, frag;

static struct code load(const char *path)
{
    FILE *f = fopen(path, "rb");
    CHECK(f && !fseek(f, 0, SEEK_END));
    struct code c = {.bytes = (size_t)ftell(f)};
    rewind(f);
    CHECK((c.words = malloc(c.bytes)) && fread(c.words, 1, c.bytes, f) == c.bytes);
    fclose(f);
    return c;
}

/* ---- the program's memory ---- */
#define ARENA (1u << 20)
static uint8_t *arena;
static size_t used;
static void *keep(const void *from, size_t bytes)
{
    void *at = arena + used;
    used = (used + bytes + 15) & ~(size_t)15;
    CHECK(used <= ARENA);
    memcpy(at, from, bytes);
    return at;
}
#define KEEP(type, ...) ((type *)keep(&(type){__VA_ARGS__}, sizeof(type)))

enum { BY_OFFSET, BY_PUSH_INDEX, BY_INDIRECT_INDEX, BY_INDIRECT_ARRAY, SOURCES };
enum { PLAIN, WHITE_BORDER, CUSTOM_BORDER, BORDER_INDEX, SWIZZLED_BORDER, REDUCTION, YCBCR, ALL_BORDER, HANGING };
static const char *const source_names[] = {"offset", "push index", "indirect index", "indirect index array"};
static const char *const hanging_names[] = {"nothing", "a border colour", "a border colour of its own", "the index of one", "a swizzled border", "a reduction", "a YCbCr conversion",
                                            "three together"};

static const VkSamplerCreateInfo *sampler(int hanging)
{
    const void *next = NULL;
    VkBorderColor border = hanging == WHITE_BORDER ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    if (hanging == CUSTOM_BORDER || hanging == BORDER_INDEX || hanging == ALL_BORDER) {
        next = KEEP(VkSamplerCustomBorderColorCreateInfoEXT, .sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT, .pNext = next,
                    .customBorderColor.float32 = {0.25f, 0.5f, 0.75f, 1}, .format = VK_FORMAT_R8G8B8A8_UNORM);
        next = KEEP(VkSamplerCustomBorderColorIndexCreateInfoEXT, .sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_INDEX_CREATE_INFO_EXT, .pNext = next,
                    .index = hanging == BORDER_INDEX ? 21 : 3);
        border = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
    }
    if (hanging == SWIZZLED_BORDER || hanging == ALL_BORDER) {
        next = KEEP(VkSamplerBorderColorComponentMappingCreateInfoEXT, .sType = VK_STRUCTURE_TYPE_SAMPLER_BORDER_COLOR_COMPONENT_MAPPING_CREATE_INFO_EXT, .pNext = next,
                    .components = {VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ONE}, .srgb = VK_TRUE);
        if (hanging == SWIZZLED_BORDER) border = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    }
    if (hanging == REDUCTION || hanging == ALL_BORDER)
        next = KEEP(VkSamplerReductionModeCreateInfo, .sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO, .pNext = next, .reductionMode = VK_SAMPLER_REDUCTION_MODE_MAX);
    if (hanging == YCBCR)
        next = KEEP(VkSamplerYcbcrConversionInfo, .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO, .pNext = next, .conversion = conversion);
    const VkSamplerAddressMode mode = hanging == PLAIN ? VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT : hanging == YCBCR ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE
                                                                                                                 : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    return KEEP(VkSamplerCreateInfo, .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .pNext = next, .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
                .addressModeU = mode, .addressModeV = mode, .addressModeW = mode, .maxLod = 7, .borderColor = border);
}

static VkDescriptorSetAndBindingMappingEXT mapping(int source, uint32_t binding, VkSpirvResourceTypeFlagsEXT mask, const VkSamplerCreateInfo *embedded)
{
    VkDescriptorSetAndBindingMappingEXT m = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_AND_BINDING_MAPPING_EXT, .firstBinding = binding, .bindingCount = 1, .resourceMask = mask};
    switch (source) {
    case BY_OFFSET:
        m.source = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_CONSTANT_OFFSET_EXT;
        m.sourceData.constantOffset = (VkDescriptorMappingSourceConstantOffsetEXT){.heapOffset = 64 * (binding + 1), .heapArrayStride = 64, .pEmbeddedSampler = embedded};
        break;
    case BY_PUSH_INDEX:
        m.source = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT;
        m.sourceData.pushIndex = (VkDescriptorMappingSourcePushIndexEXT){.heapOffset = 64, .pushOffset = 4 * binding, .heapIndexStride = 64, .heapArrayStride = 64,
                                                                        .pEmbeddedSampler = embedded};
        break;
    case BY_INDIRECT_INDEX:
        m.source = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_INDIRECT_INDEX_EXT;
        m.sourceData.indirectIndex = (VkDescriptorMappingSourceIndirectIndexEXT){.heapOffset = 64, .pushOffset = 8, .addressOffset = 4 * binding, .heapIndexStride = 64,
                                                                                .heapArrayStride = 64, .pEmbeddedSampler = embedded};
        break;
    case BY_INDIRECT_ARRAY:
        m.source = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_INDIRECT_INDEX_ARRAY_EXT;
        m.sourceData.indirectIndexArray = (VkDescriptorMappingSourceIndirectIndexArrayEXT){.heapOffset = 64, .pushOffset = 8, .addressOffset = 4 * binding,
                                                                                          .heapIndexStride = 64, .pEmbeddedSampler = embedded};
        break;
    }
    return m;
}

#define STATIC_STATE(type, name, ...) static const type name = {__VA_ARGS__}
/* a library with the whole pipeline in it, made from the arena */
static VkPipeline library(VkPipelineCache cache, int source, int hanging)
{
    CHECK(!mprotect(arena, ARENA, PROT_READ | PROT_WRITE));
    memset(arena, 0, ARENA);
    used = 0;
    /* a texture and a sampler of its own, and both in one */
    const VkSamplerCreateInfo *const embedded = sampler(hanging == YCBCR ? WHITE_BORDER : hanging), *const combined = sampler(hanging);
    const VkDescriptorSetAndBindingMappingEXT mappings[3] = {
        mapping(source, 0, VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT, NULL),
        mapping(source, 1, VK_SPIRV_RESOURCE_TYPE_SAMPLER_BIT_EXT, embedded),
        mapping(source, 2, VK_SPIRV_RESOURCE_TYPE_COMBINED_SAMPLED_IMAGE_BIT_EXT, combined),
    };
    const void *const map = KEEP(VkShaderDescriptorSetAndBindingMappingInfoEXT, .sType = VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT,
                                 .mappingCount = 3, .pMappings = keep(mappings, sizeof(mappings)));
    const VkSpecializationMapEntry entries[2] = {{0, 0, 4}, {1, 4, 4}};
    const float constants[2] = {0.375f, 5};
    const VkSpecializationInfo *const spec = KEEP(VkSpecializationInfo, 2, keep(entries, sizeof(entries)), sizeof(constants), keep(constants, sizeof(constants)));
    const VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .pName = keep("main", 5),
         .pNext = KEEP(VkShaderModuleCreateInfo, .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = vert.bytes, .pCode = keep(vert.words, vert.bytes))},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .pName = keep("main", 5), .pSpecializationInfo = spec,
         .pNext = KEEP(VkShaderModuleCreateInfo, .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .pNext = map, .codeSize = frag.bytes,
                       .pCode = keep(frag.words, frag.bytes))},
    };
    STATIC_STATE(VkPipelineVertexInputStateCreateInfo, input, .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
    STATIC_STATE(VkPipelineInputAssemblyStateCreateInfo, assembly, .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    STATIC_STATE(VkPipelineViewportStateCreateInfo, viewport, .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
    STATIC_STATE(VkPipelineRasterizationStateCreateInfo, raster, .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1);
    STATIC_STATE(VkPipelineMultisampleStateCreateInfo, samples, .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT);
    STATIC_STATE(VkPipelineDepthStencilStateCreateInfo, depth, .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO);
    static const VkPipelineColorBlendAttachmentState attachment = {.colorWriteMask = 0xf};
    STATIC_STATE(VkPipelineColorBlendStateCreateInfo, blend, .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &attachment);
    static const VkDynamicState states[] = {VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT};
    STATIC_STATE(VkPipelineDynamicStateCreateInfo, dynamic, .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = states);
    static const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
    const VkPipelineRenderingCreateInfo rendering = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &format};
    const VkPipelineCreateFlags2CreateInfo flags = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO, .pNext = &rendering,
        .flags = VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_2_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT | VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT};
    const VkGraphicsPipelineLibraryCreateInfoEXT parts = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, .pNext = &flags,
        .flags = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT | VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT |
                 VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT | VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT};
    const VkGraphicsPipelineCreateInfo info = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &parts, .stageCount = 2, .pStages = keep(stages, sizeof(stages)),
        .pVertexInputState = &input, .pInputAssemblyState = &assembly, .pViewportState = &viewport, .pRasterizationState = &raster, .pMultisampleState = &samples,
        .pDepthStencilState = &depth, .pColorBlendState = &blend, .pDynamicState = &dynamic};
    VkPipeline pipeline;
    CHECK(vkCreateGraphicsPipelines(device, cache, 1, &info, NULL, &pipeline) == VK_SUCCESS);
    return pipeline;
}

static VkPipelineCache new_cache(void)
{
    VkPipelineCache cache;
    CHECK(vkCreatePipelineCache(device, &(VkPipelineCacheCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO}, NULL, &cache) == VK_SUCCESS);
    return cache;
}

/* what the linked pipeline is, as RADV caches it */
static struct code linked(VkPipeline from)
{
    VkPipelineCache cache = new_cache();
    const VkPipelineLibraryCreateInfoKHR libraries = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, .libraryCount = 1, .pLibraries = &from};
    const VkPipelineCreateFlags2CreateInfo flags = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO, .pNext = &libraries,
        .flags = VK_PIPELINE_CREATE_2_LINK_TIME_OPTIMIZATION_BIT_EXT | VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT};
    VkPipeline pipeline;
    CHECK(vkCreateGraphicsPipelines(device, cache, 1, &(VkGraphicsPipelineCreateInfo){.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &flags}, NULL,
                                    &pipeline) == VK_SUCCESS);
    struct code data = {0};
    CHECK(vkGetPipelineCacheData(device, cache, &data.bytes, NULL) == VK_SUCCESS && data.bytes > 256 && (data.words = malloc(data.bytes)));
    CHECK(vkGetPipelineCacheData(device, cache, &data.bytes, data.words) == VK_SUCCESS);
    vkDestroyPipeline(device, pipeline, NULL);
    vkDestroyPipelineCache(device, cache, NULL);
    return data;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    CHECK(argc == 4);
    vert = load(argv[2]);
    frag = load(argv[3]);
    void *const radv = dlopen(argv[1], RTLD_NOW);
    if (!radv) printf("%s\n", dlerror());
    CHECK(radv);
    const PFN_vkGetInstanceProcAddr get = (PFN_vkGetInstanceProcAddr)dlsym(radv, "vk_icdGetInstanceProcAddr");
    CHECK(get);
    VkInstance instance;
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_4};
    CHECK(((PFN_vkCreateInstance)get(NULL, "vkCreateInstance"))(&(VkInstanceCreateInfo){.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app}, NULL,
                                                                &instance) == VK_SUCCESS);
#define LOAD(name) name = (PFN_##name)get(instance, #name); CHECK(name);
    CALLS(LOAD)
    uint32_t count = 1;
    VkPhysicalDevice physical;
    CHECK(vkEnumeratePhysicalDevices(instance, &count, &physical) >= 0 && count == 1);
    VkPhysicalDeviceDescriptorHeapFeaturesEXT heap = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT};
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT, .pNext = &heap};
    VkPhysicalDeviceCustomBorderColorFeaturesEXT custom = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT, .pNext = &gpl};
    VkPhysicalDeviceBorderColorSwizzleFeaturesEXT swizzle = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BORDER_COLOR_SWIZZLE_FEATURES_EXT, .pNext = &custom};
    VkPhysicalDeviceVulkan14Features v14 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES, .pNext = &swizzle};
    VkPhysicalDeviceVulkan13Features v13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &v14};
    VkPhysicalDeviceVulkan12Features v12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &v13};
    VkPhysicalDeviceVulkan11Features v11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &v12};
    VkPhysicalDeviceFeatures2 features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &v11};
    vkGetPhysicalDeviceFeatures2(physical, &features);
    CHECK(heap.descriptorHeap && gpl.graphicsPipelineLibrary && custom.customBorderColors && v14.maintenance5 && v13.dynamicRendering && v12.bufferDeviceAddress &&
          v11.samplerYcbcrConversion);
    const char *const extensions[] = {"VK_EXT_descriptor_heap", "VK_KHR_pipeline_library", "VK_EXT_graphics_pipeline_library", "VK_EXT_custom_border_color",
                                      "VK_EXT_border_color_swizzle"};
    const VkDeviceQueueCreateInfo queue = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &(float){1}};
    CHECK(vkCreateDevice(physical, &(VkDeviceCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &features, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue,
                                                         .enabledExtensionCount = 5, .ppEnabledExtensionNames = extensions}, NULL, &device) == VK_SUCCESS);
    CHECK(vkCreateSamplerYcbcrConversion(device, &(VkSamplerYcbcrConversionCreateInfo){.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO,
              .format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, .ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709, .ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_NARROW,
              .xChromaOffset = VK_CHROMA_LOCATION_MIDPOINT, .yChromaOffset = VK_CHROMA_LOCATION_MIDPOINT, .chromaFilter = VK_FILTER_LINEAR}, NULL, &conversion) == VK_SUCCESS);
    arena = mmap(NULL, ARENA, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(arena != MAP_FAILED);

    struct code plain[SOURCES] = {0};
    for (int source = 0; source < SOURCES; source++)
        for (int hanging = 0; hanging < HANGING; hanging++) {
            printf("radv-library-samplers: by %s, %s\n", source_names[source], hanging_names[hanging]);
            VkPipelineCache cache = new_cache();
            VkPipeline compiled = library(cache, source, hanging);
            struct code there = linked(compiled);
            CHECK(!mprotect(arena, ARENA, PROT_NONE));
            struct code gone = linked(compiled);                    /* the library keeps its compiled shaders */
            VkPipeline cached = library(cache, source, hanging);
            struct code cached_there = linked(cached);
            CHECK(!mprotect(arena, ARENA, PROT_NONE));
            struct code cached_gone = linked(cached);               /* the library keeps the stages, to compile them now */
            CHECK(gone.bytes == there.bytes && !memcmp(gone.words, there.words, there.bytes));
            CHECK(cached_there.bytes == there.bytes && !memcmp(cached_there.words, there.words, there.bytes));
            CHECK(cached_gone.bytes == there.bytes && !memcmp(cached_gone.words, there.words, there.bytes));
            /* each thing that hangs on a sampler is in the shader: without it the shader is another */
            if (!hanging) plain[source] = there;
            else CHECK(there.bytes != plain[source].bytes || memcmp(there.words, plain[source].words, there.bytes));
            vkDestroyPipeline(device, compiled, NULL);
            vkDestroyPipeline(device, cached, NULL);
            vkDestroyPipelineCache(device, cache, NULL);
        }
    vkDestroySamplerYcbcrConversion(device, conversion, NULL);
    vkDestroyDevice(device, NULL);
    printf("radv-library-samplers: PASS: %d libraries out of the cache, linked after the program's memory was gone\n", SOURCES * HANGING);
    return 0;
}
