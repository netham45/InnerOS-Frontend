/* Host test of core/vulkan-loader.c: vkGetInstanceProcAddr is resolved once and served from the cache; a dl layer that answers "Invalid argument"
 * to dlsym afterwards (the R24 console state) no longer refuses a context; a handle that stops resolving is reopened once.
 * The test supplies its own dlopen/dlsym/dlerror (they interpose for this executable).
 * cc -std=gnu11 -Wall -Wextra -Werror -pthread -Igpu-server/include -o build/vulkan-loader-test gpu-server/tests/vulkan-loader.c \
 *    gpu-server/core/vulkan-loader.c && build/vulkan-loader-test && build/vulkan-loader-test reopen */
#include "ps5wl_vulkan.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static int opens, dlsyms;
static int dl_mode;      /* 0: everything resolves; 1: dlsym on the first handle answers EINVAL; 2: dlsym always fails */
static const char *last_error;
static char handle_a, handle_b, symbol;

void *dlopen(const char *path, int flags)
{
    (void)path;
    (void)flags;
    return ++opens == 1 ? (void *)&handle_a : (void *)&handle_b;
}
void *dlsym(void *handle, const char *name)
{
    dlsyms++;
    if (dl_mode == 2 || (dl_mode == 1 && handle == &handle_a) || strcmp(name, "vkGetInstanceProcAddr")) {
        last_error = "Invalid argument";
        return NULL;
    }
    last_error = NULL;
    return &symbol;
}
char *dlerror(void)
{
    const char *e = last_error;
    last_error = NULL;
    return (char *)e;
}

int main(int argc, char **argv)
{
    (void)argv;
    char why[400];
    if (argc > 1) {      /* the handle already answers EINVAL when the first context asks: it is reopened once */
        dl_mode = 1;
        assert(ps5wl_vulkan_instance_proc_addr(why, sizeof(why)) == &symbol && opens == 2);
        puts("reopened: a handle that stops resolving is opened again and resolves");
        dl_mode = 2;
        assert(ps5wl_vulkan_instance_proc_addr(why, sizeof(why)) == &symbol);
        puts("LOADER PASS (reopen)");
        return 0;
    }
    /* 1. resolved once; later calls never touch dlsym again */
    void *first = ps5wl_vulkan_instance_proc_addr(why, sizeof(why));
    assert(first == &symbol && dlsyms == 1);
    dl_mode = 2;                                          /* from now on every dlsym fails with EINVAL */
    for (int i = 0; i < 5; i++) assert(ps5wl_vulkan_instance_proc_addr(why, sizeof(why)) == &symbol);
    assert(dlsyms == 1 && opens == 1);
    puts("cached: one dlsym for the process; later contexts succeed while dlsym answers EINVAL");
    puts("LOADER PASS");
    return 0;
}
