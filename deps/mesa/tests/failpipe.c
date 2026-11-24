// LD_PRELOAD: makes every Nth vkCreateGraphicsPipelines that creates a pipeline LIBRARY fail with VK_ERROR_OUT_OF_DEVICE_MEMORY (pPipelines[0] = VK_NULL_HANDLE),
// the way a refused shader BO fails it on the console. FAILPIPE_EVERY=N (default 3). Counts to stderr at exit.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>
static void *realh;
static void *loadreal(void){ if(!realh){ realh=dlopen(getenv("FAILPIPE_REAL"),RTLD_NOW|RTLD_LOCAL); if(!realh){fprintf(stderr,"failpipe: cannot load real loader\n"); abort();} } return realh; }
static PFN_vkCreateGraphicsPipelines real_cgp;
static PFN_vkGetDeviceProcAddr real_gdpa;
static PFN_vkGetInstanceProcAddr real_gipa;
static atomic_uint libs_seen, libs_failed, others;
static unsigned every = 3, burst = 1;
static VKAPI_ATTR VkResult VKAPI_CALL my_cgp(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out)
{
    if (n == 1 && (ci[0].flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR)) {
        unsigned k = atomic_fetch_add(&libs_seen, 1) + 1;
        if ((k - 1) % every < burst) { out[0] = VK_NULL_HANDLE; atomic_fetch_add(&libs_failed, 1); fprintf(stderr, "failpipe: library creation #%u failed (injected)\n", k); return VK_ERROR_OUT_OF_DEVICE_MEMORY; }
    } else atomic_fetch_add(&others, 1);
    return real_cgp(d, c, n, ci, a, out);
}
static PFN_vkVoidFunction wrap(const char *name, PFN_vkVoidFunction f)
{
    if (f && !strcmp(name, "vkCreateGraphicsPipelines")) { real_cgp = (PFN_vkCreateGraphicsPipelines)f; return (PFN_vkVoidFunction)my_cgp; }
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
__attribute__((constructor)) static void ctor(void) { const char *e = getenv("FAILPIPE_EVERY"); if (e) every = (unsigned)atoi(e); if (!every) every = 3; e = getenv("FAILPIPE_BURST"); if (e) burst = (unsigned)atoi(e); }
__attribute__((destructor)) static void dtor(void) { fprintf(stderr, "failpipe: library creations seen=%u failed=%u other pipeline creations=%u\n", libs_seen, libs_failed, others); }
