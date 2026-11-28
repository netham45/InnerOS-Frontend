#include "ps5wl_vulkan.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static pthread_once_t once = PTHREAD_ONCE_INIT;
static void *library;
static void load_library(void) {
 const char *path = getenv("PS5WL_VULKAN_LIBRARY");
#ifdef PS5WL_PS5
 if (!path) path = PS5WL_LIB_DIR "/libvulkan.so.1";
#endif
 library = dlopen(path ? path : "libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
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

