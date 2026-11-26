#ifndef PS5WL_VULKAN_H
#define PS5WL_VULKAN_H
/* The process-lifetime Vulkan library handle behind the compositor's vkXxx trampolines (tools/vulkan-trampolines.py): on the console
 * RADV (/data/ps5wl/libvulkan.so.1), which the embedded stock virglrenderer's vkr links directly (-lvulkan) and so shares. Never dlclosed. */
void *ps5wl_vulkan_library(void);
void *ps5wl_vulkan_symbol(const char *name);
#endif
