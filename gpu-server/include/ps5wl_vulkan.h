#ifndef PS5WL_VULKAN_H
#define PS5WL_VULKAN_H
/* A process-lifetime RADV handle. The compositor and vkr never load separate
 * copies or dlclose this handle while another Vulkan owner can still use it. */
void *ps5wl_vulkan_library(void);
void *ps5wl_vulkan_symbol(const char *name);
#endif
