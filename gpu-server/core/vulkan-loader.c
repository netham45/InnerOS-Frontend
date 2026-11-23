#include "ps5wl_vulkan.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static pthread_once_t once = PTHREAD_ONCE_INIT;
static void *library;
static const char *library_path;
static void load_library(void) {
 const char *path = getenv("PS5WL_VULKAN_LIBRARY");
#ifdef PS5WL_PS5
 if (!path) path = "/data/ps5wl/libvulkan.so.1";
#endif
 library_path = path ? path : "libvulkan.so.1";
 library = dlopen(library_path, RTLD_NOW | RTLD_LOCAL);
 if (!library && !path) library = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
 if (!library) fprintf(stderr, "shared Vulkan load failed: %s\n", dlerror());
}
void *ps5wl_vulkan_library(void) {
 pthread_once(&once, load_library);
 return library;
}
void *ps5wl_vulkan_symbol(const char *name) {
 void *handle = ps5wl_vulkan_library();
 return handle ? dlsym(handle, name) : NULL;
}

/* vkGetInstanceProcAddr of the shared library, resolved ONCE and then served from a cache.  Every Venus context needs it; resolving it with
 * dlsym on each context made the context depend on the state of the process's dl bookkeeping at that moment: after a GL client had come and
 * gone, dlsym on the (unchanged) handle answered "Invalid argument" (R24: vkr dlerror, every Vulkan client refused from then on) while the
 * library itself stayed mapped and in use by the compositor.  A handle that no longer resolves is reopened once.  NULL with a reason in
 * `why` when neither works. */
static pthread_mutex_t proc_addr_lock = PTHREAD_MUTEX_INITIALIZER;
static void *proc_addr;
static void *resolve_proc_addr(void *handle, char *why, size_t why_size, const char *what)
{
 void *address = dlsym(handle, "vkGetInstanceProcAddr");
 if (address) return address;
 const char *first = dlerror();
 address = dlsym(handle, "vk_icdGetInstanceProcAddr");
 if (address) return address;
 const char *second = dlerror();
 snprintf(why, why_size, "%s handle=%p: vkGetInstanceProcAddr: %s; vk_icdGetInstanceProcAddr: %s", what, handle, first ? first : "none",
          second ? second : "none");
 return NULL;
}
void *ps5wl_vulkan_instance_proc_addr(char *why, size_t why_size)
{
 pthread_mutex_lock(&proc_addr_lock);
 void *address = proc_addr;
 if (!address) {
  why[0] = 0;
  void *handle = ps5wl_vulkan_library();
  if (!handle) {
   snprintf(why, why_size, "the Vulkan library did not load");
  } else {
   address = resolve_proc_addr(handle, why, why_size, "cached");
   if (!address && library_path) {
    void *again = dlopen(library_path, RTLD_NOW | RTLD_LOCAL);
    if (again) {
     char second[160];
     address = resolve_proc_addr(again, second, sizeof(second), "reopened");
     if (!address) {
      size_t used = strlen(why);
      snprintf(why + used, why_size - used, " | %s", second);
     }
    } else {
     size_t used = strlen(why);
     snprintf(why + used, why_size - used, " | reopen failed: %s", dlerror());
    }
   }
  }
  if (address) proc_addr = address;
 }
 pthread_mutex_unlock(&proc_addr_lock);
 return address;
}
