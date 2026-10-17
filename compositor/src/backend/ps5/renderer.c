#include "ps5.h"
#include "ps5log.h"
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#include <wlr/render/pixman.h>
#include <wlr/render/vulkan.h>
#ifndef PS5WL_RENDERER_DEFAULT
#define PS5WL_RENDERER_DEFAULT "pixman"
#endif
static VkInstance instance;
struct wlr_renderer *ps5_renderer_create(bool *gpu) {
 const char *choice = getenv("PS5WL_RENDERER");
 if (!choice) choice = PS5WL_RENDERER_DEFAULT;
 *gpu = false;
 ps5log("renderer selection PS5WL_RENDERER=%s", choice);
 if (!strcmp(choice, "pixman")) return wlr_pixman_renderer_create();
 if (strcmp(choice, "vulkan")) { ps5log("invalid renderer; choose vulkan or pixman"); return NULL; }
 VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
  .pApplicationName = "ps5wl", .apiVersion = VK_API_VERSION_1_1};
 VkInstanceCreateInfo create = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
 VkResult result = vkCreateInstance(&create, NULL, &instance);
 ps5log("renderer vkCreateInstance result=%d", result);
 if (result != VK_SUCCESS) return NULL;
 VkPhysicalDevice physical; uint32_t count = 1;
 result = vkEnumeratePhysicalDevices(instance, &count, &physical);
 if (result != VK_SUCCESS || !count) { ps5_renderer_finish(); return NULL; }
 struct wlr_renderer *renderer = wlr_vk_renderer_create_with_instance(instance, physical);
 if (!renderer) { ps5_renderer_finish(); return NULL; }
 *gpu = true;
 return renderer;
}
void ps5_renderer_finish(void) {
 if (instance) vkDestroyInstance(instance, NULL);
 instance = VK_NULL_HANDLE;
}
