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
 /* A replacement after a device loss (ps5wl.c server_renderer_replace) makes a new device on the same instance: the lost renderer, kept alive on purpose, still uses it. */
 const bool first = instance == VK_NULL_HANDLE;
 if (first) {
  VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
   .pApplicationName = "ps5wl", .apiVersion = VK_API_VERSION_1_1};
  VkInstanceCreateInfo create = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
  VkResult result = vkCreateInstance(&create, NULL, &instance);
  ps5log("renderer vkCreateInstance result=%d", result);
  if (result != VK_SUCCESS) return NULL;
 }
 VkPhysicalDevice physical; uint32_t count = 1;
 VkResult result = vkEnumeratePhysicalDevices(instance, &count, &physical);
 if (result != VK_SUCCESS || !count) { if (first) ps5_renderer_finish(); return NULL; }
 struct wlr_renderer *renderer = wlr_vk_renderer_create_with_instance(instance, physical);
 if (!renderer) { if (first) ps5_renderer_finish(); return NULL; }
 *gpu = true;
 return renderer;
}
bool ps5_renderer_drain(struct wlr_renderer *renderer) {
 if (!wlr_renderer_is_vk(renderer)) return true;
 VkDevice dev = wlr_vk_renderer_get_device(renderer);
 VkQueue queue;
 vkGetDeviceQueue(dev, wlr_vk_renderer_get_queue_family(renderer), 0, &queue);
 VkFence fence;
 VkFenceCreateInfo create = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
 VkResult rc = vkCreateFence(dev, &create, NULL, &fence);
 if (rc == VK_SUCCESS) {
  /* wlroots uses one queue. A fence after all its submissions covers uploads
   * as well as the last scanout. Do not enter its unbounded idle waits on failure. */
  rc = vkQueueSubmit(queue, 0, NULL, fence);
  if (rc == VK_SUCCESS)
   rc = vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_C(2000000000));
  /* An unsuccessful wait may leave the fence in use. Keep it with the
   * other live GPU objects until the application exits. */
  if (rc == VK_SUCCESS) vkDestroyFence(dev, fence, NULL);
 }
 if (rc != VK_SUCCESS) ps5log("wlroots Vulkan drain failed rc=%d", rc);
 return rc == VK_SUCCESS;
}
void ps5_renderer_finish(void) {
 if (instance) vkDestroyInstance(instance, NULL);
 instance = VK_NULL_HANDLE;
}
