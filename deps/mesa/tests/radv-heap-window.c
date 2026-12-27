/* Mesa patches 0223 and 0224: a host pointer imported for descriptor heaps has its GPU address in the 32-bit window, over the same pages, also after the GPU server has put
 * other pages behind the pointer. The real RADV with the PS5 winsys over its host model; radv-heap-window.sh builds and runs it.
 *   radv-heap-window path/to/libvulkan_radeon.so */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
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
#define CALLS(X) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceMemoryProperties) X(vkCreateDevice) X(vkDestroyDevice) X(vkAllocateMemory) X(vkFreeMemory) \
    X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkGetBufferDeviceAddress) X(vkWriteResourceDescriptorsEXT) \
    X(vkGetPhysicalDeviceDescriptorSizeEXT)
#define DECLARE(name) static PFN_##name name;
CALLS(DECLARE)

#define BYTES (UINT64_C(4) << 20)

/* what the GPU server is told */
static const void *imported, *retired;
__attribute__((visibility("default"))) void ps5wl_host_pointer_imported(const void *pointer, uint64_t bytes)
{
    CHECK(bytes == BYTES);
    imported = pointer;
}
static uint64_t window_address;
/* is there memory at an address: the kernel reads it, or refuses */
static bool backed(uint64_t address)
{
    int ends[2];
    CHECK(!pipe(ends));
    const bool ok = write(ends[1], (const void *)(uintptr_t)address, 1) == 1;
    CHECK(ok || errno == EFAULT);
    close(ends[0]);
    close(ends[1]);
    return ok;
}
__attribute__((visibility("default"))) void ps5wl_host_pointer_retired(const void *pointer, uint64_t bytes)
{
    CHECK(bytes == BYTES);
    CHECK(!window_address || !backed(window_address));      /* the owner may unmap the pages now: RADV's mapping of them has gone */
    retired = pointer;
}

/* what the server does: 2 MiB of the guest's pages, 1 MiB into the pointer's memory, become others of the file */
struct ps5wl_moved { const void *va; uint64_t bytes; };
static struct { uint8_t *at; int fd, calls, refuse; } server;
#define MOVED (UINT64_C(2) << 20)
static int move_pages(void *data, int back)
{
    CHECK(data == &server);
    server.calls++;
    if (server.refuse) return server.refuse;
    if (!back) CHECK(pwrite(server.fd, server.at, MOVED, BYTES) == (ssize_t)MOVED);
    CHECK(mmap(server.at, MOVED, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, server.fd, back ? BYTES / 4 : BYTES) == server.at);
    return 0;
}

static VkDevice device;
static VkBuffer buffer_of(VkBufferUsageFlags2 usage, uint32_t *types)
{
    const VkBufferUsageFlags2CreateInfo flags = {.sType = VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO, .usage = usage | VK_BUFFER_USAGE_2_SHADER_DEVICE_ADDRESS_BIT};
    const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &flags, .size = BYTES};
    VkBuffer buffer;
    CHECK(vkCreateBuffer(device, &info, NULL, &buffer) == VK_SUCCESS);
    VkMemoryRequirements reqs;
    vkGetBufferMemoryRequirements(device, buffer, &reqs);
    *types = reqs.memoryTypeBits;
    return buffer;
}

static uint64_t bind(VkBuffer buffer, uint32_t type, void *pointer, VkDeviceMemory *memory)
{
    const VkMemoryAllocateFlagsInfo flags = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    const VkImportMemoryHostPointerInfoEXT host = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, .pNext = &flags,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = pointer};
    const VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = pointer ? (const void *)&host : &flags, .allocationSize = BYTES,
                                       .memoryTypeIndex = type};
    CHECK(vkAllocateMemory(device, &info, NULL, memory) == VK_SUCCESS);
    CHECK(vkBindBufferMemory(device, buffer, *memory, 0) == VK_SUCCESS);
    return vkGetBufferDeviceAddress(device, &(VkBufferDeviceAddressInfo){.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = buffer});
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    void *const radv = dlopen(argv[1], RTLD_NOW);
    if (!radv) printf("%s\n", dlerror());
    CHECK(radv);
    const PFN_vkGetInstanceProcAddr get = (PFN_vkGetInstanceProcAddr)dlsym(radv, "vk_icdGetInstanceProcAddr");
    void (*const import_window32)(int) = (void (*)(int))dlsym(radv, "ps5wl_radv_import_window32");
    void (*const reap)(void) = (void (*)(void))dlsym(radv, "ps5wl_radv_reap_retired");
    CHECK(get && import_window32 && reap);
    VkInstance instance;
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
    CHECK(((PFN_vkCreateInstance)get(NULL, "vkCreateInstance"))(&(VkInstanceCreateInfo){.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app}, NULL,
                                                                &instance) == VK_SUCCESS);
#define LOAD(name) name = (PFN_##name)get(instance, #name); CHECK(name);
    CALLS(LOAD)
    uint32_t count = 1;
    VkPhysicalDevice physical;
    CHECK(vkEnumeratePhysicalDevices(instance, &count, &physical) >= 0 && count == 1);
    const char *const extensions[] = {"VK_EXT_external_memory_host", "VK_EXT_descriptor_heap", "VK_KHR_maintenance5"};
    VkPhysicalDeviceDescriptorHeapFeaturesEXT heap = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT, .descriptorHeap = VK_TRUE};
    VkPhysicalDeviceMaintenance5Features m5 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES, .pNext = &heap, .maintenance5 = VK_TRUE};
    VkPhysicalDeviceBufferDeviceAddressFeatures address = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES, .pNext = &m5, .bufferDeviceAddress = VK_TRUE};
    const VkDeviceQueueCreateInfo queue = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &(float){1}};
    CHECK(vkCreateDevice(physical, &(VkDeviceCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &address, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue,
                                                         .enabledExtensionCount = 3, .ppEnabledExtensionNames = extensions}, NULL, &device) == VK_SUCCESS);

    /* RADV repeats each type for the window, and a heap takes those alone: what vkr 0234 builds on */
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(physical, &props);
    uint32_t repeated = 0, heap_types, data_types;
    for (uint32_t i = 0; i < props.memoryTypeCount; i++)
        for (uint32_t n = 0; n < i; n++)
            if (props.memoryTypes[n].propertyFlags == props.memoryTypes[i].propertyFlags) repeated |= 1u << i;
    VkBuffer heap_buffer = buffer_of(VK_BUFFER_USAGE_2_DESCRIPTOR_HEAP_BIT_EXT, &heap_types), data_buffer = buffer_of(VK_BUFFER_USAGE_2_STORAGE_BUFFER_BIT, &data_types);
    CHECK(repeated && heap_types == repeated && !(data_types & repeated));

    /* where RADV's own heap memory lies: the window's upper half of an address */
    VkBuffer own_buffer = buffer_of(VK_BUFFER_USAGE_2_DESCRIPTOR_HEAP_BIT_EXT, &heap_types);
    VkDeviceMemory own_memory, heap_memory, data_memory;
    const uint32_t window = (uint32_t)(bind(own_buffer, (uint32_t)__builtin_ctz(heap_types), NULL, &own_memory) >> 32);

    /* guest pages, not 2 MiB aligned */
    const int fd = memfd_create("guest", 0);
    CHECK(fd >= 0 && !ftruncate(fd, 2 * BYTES));
    uint8_t *const pages = mmap(NULL, BYTES + 0x210000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint8_t *const pointer = (uint8_t *)((((uintptr_t)pages + 0xffff) & ~(uintptr_t)0xffff) + 0x10000);
    CHECK(pages != MAP_FAILED && mmap(pointer, BYTES, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) == pointer);

    CHECK(bind(data_buffer, 0, pointer, &data_memory) == (uintptr_t)pointer && imported == pointer);    /* an ordinary import stays where it is */
    imported = NULL;
    import_window32(1);
    window_address = bind(heap_buffer, 0, pointer, &heap_memory);
    import_window32(0);
    CHECK(imported == pointer && window_address != (uintptr_t)pointer && window_address >> 32 == window && (window_address + BYTES - 1) >> 32 == window);

    /* a descriptor the program copies through its pointer is what the GPU's address holds */
    uint8_t descriptor[64] = {0};
    const VkDeviceAddressRangeEXT range = {.address = (uintptr_t)pointer, .size = 256};
    const VkResourceDescriptorInfoEXT resource = {.sType = VK_STRUCTURE_TYPE_RESOURCE_DESCRIPTOR_INFO_EXT, .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .data.pAddressRange = &range};
    const VkHostAddressRangeEXT to = {.address = descriptor, .size = vkGetPhysicalDeviceDescriptorSizeEXT(physical, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)};
    CHECK(to.size && to.size <= sizeof(descriptor) && vkWriteResourceDescriptorsEXT(device, 1, &resource, &to) == VK_SUCCESS);
    memcpy(pointer + BYTES - 64, descriptor, to.size);
    CHECK(!memcmp((const void *)(uintptr_t)(window_address + BYTES - 64), descriptor, to.size) && memcmp(descriptor, (uint8_t[64]){0}, to.size));

    /* the server moves pages: the GPU's address in the window has the new ones, with what the old ones held, and nothing else changes */
    int (*const move)(const struct ps5wl_moved *, uint32_t, uint64_t, int (*)(void *, int), void *) =
        (int (*)(const struct ps5wl_moved *, uint32_t, uint64_t, int (*)(void *, int), void *))dlsym(radv, "ps5wl_radv_memory_move");
    CHECK(move);
    volatile uint32_t *const through = (volatile uint32_t *)(uintptr_t)window_address, *const own = (volatile uint32_t *)pointer;
    for (uint32_t i = 0; i < BYTES / 8; i += 1024) own[i] = i + 1;
    server.at = pointer + BYTES / 4;
    server.fd = fd;
    const struct ps5wl_moved moved = {server.at, MOVED};
    server.refuse = ENOMEM;
    CHECK(move(&moved, 1, 500000000, move_pages, &server) == ENOMEM && server.calls == 1);
    server.refuse = 0;
    CHECK(move(&moved, 1, 500000000, move_pages, &server) == 0 && server.calls == 2);
    for (uint32_t i = 0; i < BYTES / 8; i += 1024) CHECK(through[i] == i + 1 && own[i] == i + 1);
    own[BYTES / 16 + 7] = 0x5c;                                                                         /* in the moved part: one memory at both addresses, the new one */
    uint32_t word;
    CHECK(through[BYTES / 16 + 7] == 0x5c && pread(fd, &word, 4, BYTES + 28) == 4 && word == 0x5c && pread(fd, &word, 4, BYTES / 4 + 28) == 4 && word != 0x5c);
    CHECK(!memcmp((const void *)(uintptr_t)(window_address + BYTES - 64), descriptor, to.size));

    vkDestroyBuffer(device, heap_buffer, NULL);
    vkFreeMemory(device, heap_memory, NULL);
    reap();
    CHECK(retired == pointer && backed((uintptr_t)pointer));
    window_address = 0;
    /* and its place in the window is free again: more than the window holds, one after the other */
    for (unsigned i = 0; i < 2048; i++) {
        heap_buffer = buffer_of(VK_BUFFER_USAGE_2_DESCRIPTOR_HEAP_BIT_EXT, &heap_types);
        import_window32(1);
        CHECK(bind(heap_buffer, 0, pointer, &heap_memory) >> 32 == window);
        import_window32(0);
        vkDestroyBuffer(device, heap_buffer, NULL);
        vkFreeMemory(device, heap_memory, NULL);
        reap();
    }
    vkDestroyBuffer(device, data_buffer, NULL);
    vkFreeMemory(device, data_memory, NULL);
    vkDestroyBuffer(device, own_buffer, NULL);
    vkFreeMemory(device, own_memory, NULL);
    vkDestroyDevice(device, NULL);
    puts("radv-heap-window: guest pages for a heap have an address in the 32-bit window, also after they were moved; an ordinary import keeps its own");
    return 0;
}
