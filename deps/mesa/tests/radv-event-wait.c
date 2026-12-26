/* Mesa patch 0222: programs share the console's one GPU queue, and work that waits for a vkSetEvent() must not stop the others. The real RADV with the PS5
 * winsys, its software queue and feeder, over radv-event-gpu.inc, which runs packets in order. radv-event-wait.sh builds and runs it.
 *   radv-event-wait path/to/libvulkan_radeon.so
 * One program draws "frames" (a small fill and a fence) all the time. Beside it others submit work that waits for events, and are killed: what the GPU server does
 * then (vkr_device_finish_work, patch 0231) and vkDestroyDevice. No frame may take longer than 16 ms, and a killed program is gone within a second. */
#include <dlfcn.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#ifndef FRAME_MS                                /* a build with a sanitizer needs more */
#define FRAME_MS 16
#endif
#define CALLS(X) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceMemoryProperties) X(vkCreateDevice) X(vkDestroyDevice) X(vkGetDeviceProcAddr) \
    X(vkGetDeviceQueue) X(vkQueueSubmit) X(vkDeviceWaitIdle) X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory) X(vkCreateBuffer) X(vkDestroyBuffer) \
    X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) \
    X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkCmdFillBuffer) X(vkCmdWaitEvents) X(vkCmdSetEvent) X(vkCmdResetEvent) X(vkCreateEvent) \
    X(vkDestroyEvent) X(vkSetEvent) X(vkResetEvent) X(vkGetEventStatus) X(vkCreateFence) X(vkDestroyFence) X(vkResetFences) X(vkWaitForFences) \
    X(vkGetFenceStatus) X(vkCreateSemaphore) X(vkDestroySemaphore)
#define DECLARE(name) static PFN_##name name;
CALLS(DECLARE)
static PFN_vkGetInstanceProcAddr get;
static VkInstance instance;
static VkPhysicalDevice physical;
static unsigned (*gpu_early)(void);
static int (*memory_by_device)(char *, size_t);

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static _Noreturn void fail(const char *what, long code)
{
    printf("FAIL %s: %ld\n", what, code);
    _exit(1);
}
#define VK(call) do { const VkResult r_ = (call); if (r_ != VK_SUCCESS) fail(#call, r_); } while (0)
#define CHECK(cond) do { if (!(cond)) fail(#cond, __LINE__); } while (0)

enum { EVENTS = 2, SEMAPHORES = 2, COMMANDS = 6 };
struct program {
    VkDevice device;
    VkQueue queue;
    VkCommandPool pool;
    VkCommandBuffer commands[COMMANDS];
    VkBuffer buffer;
    VkDeviceMemory memory;
    volatile uint32_t *words;
    VkEvent events[EVENTS];
    VkSemaphore semaphores[SEMAPHORES];
    VkFence fence;
};

static struct program start_program(void)
{
    struct program p = {0};
    const float one = 1;
    const char *const extension = "VK_KHR_external_semaphore_fd";
    const VkDeviceQueueCreateInfo q = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &one};
    const VkDeviceCreateInfo d = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q,
                                  .enabledExtensionCount = 1, .ppEnabledExtensionNames = &extension};
    VK(vkCreateDevice(physical, &d, NULL, &p.device));
    vkGetDeviceQueue(p.device, 0, 0, &p.queue);
    const VkCommandPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    VK(vkCreateCommandPool(p.device, &pool, NULL, &p.pool));
    const VkCommandBufferAllocateInfo c = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = p.pool, .commandBufferCount = COMMANDS};
    VK(vkAllocateCommandBuffers(p.device, &c, p.commands));
    const VkBufferCreateInfo b = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 4096, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VK(vkCreateBuffer(p.device, &b, NULL, &p.buffer));
    VkMemoryRequirements needs;
    VkPhysicalDeviceMemoryProperties memory;
    vkGetBufferMemoryRequirements(p.device, p.buffer, &needs);
    vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    uint32_t type = 0;
    while (type < memory.memoryTypeCount && !(needs.memoryTypeBits >> type & 1 && memory.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) type++;
    const VkMemoryAllocateInfo m = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = needs.size, .memoryTypeIndex = type};
    VK(vkAllocateMemory(p.device, &m, NULL, &p.memory));
    VK(vkBindBufferMemory(p.device, p.buffer, p.memory, 0));
    VK(vkMapMemory(p.device, p.memory, 0, VK_WHOLE_SIZE, 0, (void **)&p.words));
    memset((void *)p.words, 0, 4096);
    const VkEventCreateInfo e = {.sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
    for (int i = 0; i < EVENTS; i++) VK(vkCreateEvent(p.device, &e, NULL, &p.events[i]));
    const VkExportSemaphoreCreateInfo x = {.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO, .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
    const VkSemaphoreCreateInfo s = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &x};
    for (int i = 0; i < SEMAPHORES; i++) VK(vkCreateSemaphore(p.device, &s, NULL, &p.semaphores[i]));
    const VkFenceCreateInfo f = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VK(vkCreateFence(p.device, &f, NULL, &p.fence));
    return p;
}

/* What a command buffer does, one letter each: s, r, w set, reset and wait for the event of the next digit; f fills word n (the next digit) with 1. */
static VkCommandBuffer record(struct program *p, int which, const char *what)
{
    const VkCommandBuffer c = p->commands[which];
    const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    const VkPipelineStageFlags all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VK(vkBeginCommandBuffer(c, &begin));
    for (; *what; what += 2) {
        const int n = what[1] - '0';
        if (*what == 's') vkCmdSetEvent(c, p->events[n], all);
        if (*what == 'r') vkCmdResetEvent(c, p->events[n], all);
        if (*what == 'w') vkCmdWaitEvents(c, 1, &p->events[n], all | VK_PIPELINE_STAGE_HOST_BIT, all, 0, NULL, 0, NULL, 0, NULL);
        if (*what == 'f') vkCmdFillBuffer(c, p->buffer, 4 * n, 4, 1);
    }
    VK(vkEndCommandBuffer(c));
    return c;
}

static void submit(struct program *p, VkCommandBuffer commands, VkSemaphore wait, VkSemaphore signal, VkFence fence)
{
    const VkPipelineStageFlags all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const VkSubmitInfo s = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = wait != VK_NULL_HANDLE, .pWaitSemaphores = &wait, .pWaitDstStageMask = &all,
                            .commandBufferCount = 1, .pCommandBuffers = &commands, .signalSemaphoreCount = signal != VK_NULL_HANDLE, .pSignalSemaphores = &signal};
    VK(vkQueueSubmit(p->queue, 1, &s, fence));
}

static void finish(struct program *p)
{
    VK(vkWaitForFences(p->device, 1, &p->fence, VK_TRUE, 2000000000));
    VK(vkResetFences(p->device, 1, &p->fence));
}

static void destroy(struct program *p)
{
    VK(vkDeviceWaitIdle(p->device));
    for (int i = 0; i < EVENTS; i++) vkDestroyEvent(p->device, p->events[i], NULL);
    for (int i = 0; i < SEMAPHORES; i++) vkDestroySemaphore(p->device, p->semaphores[i], NULL);
    vkDestroyFence(p->device, p->fence, NULL);
    vkDestroyCommandPool(p->device, p->pool, NULL);
    vkDestroyBuffer(p->device, p->buffer, NULL);
    vkFreeMemory(p->device, p->memory, NULL);
    vkDestroyDevice(p->device, NULL);
}

/* The other program. A frame that is still waiting counts as long as it has waited. */
static _Atomic double longest, begun;
static atomic_uint frames;

static void *draw(void *unused)
{
    (void)unused;
    struct program p = start_program();
    for (;;) {
        begun = now_ms();
        p.words[0] = 0;
        submit(&p, record(&p, 0, "f0"), VK_NULL_HANDLE, VK_NULL_HANDLE, p.fence);
        VK(vkWaitForFences(p.device, 1, &p.fence, VK_TRUE, UINT64_MAX));
        VK(vkResetFences(p.device, 1, &p.fence));
        CHECK(p.words[0] == 1);
        const double took = now_ms() - begun;
        if (took > longest) longest = took;
        frames++;
        usleep(500);
    }
}

static void watch(void)
{
    const unsigned first = frames;
    while (frames == first) usleep(100);        /* the one before is over */
    longest = 0;
}

static double watched(void)
{
    const double waits = now_ms() - begun;
    return waits > longest ? waits : longest;
}

/* Kills a program: ran says whether its last fill still ran. `alive_ms` after its submission; the other one is watched from then on, or, with `throughout`, before too. */
static void killed(const char *name, const char *first, const char *second, unsigned alive_ms, bool throughout, bool ran)
{
    struct program p = start_program();
    const unsigned early = gpu_early();
    record(&p, 5, "s0");                        /* the GPU could set it too: never submitted */
    const VkCommandBuffer a = record(&p, 0, first), b = second ? record(&p, 1, second) : VK_NULL_HANDLE;
    watch();
    submit(&p, a, VK_NULL_HANDLE, second ? p.semaphores[0] : VK_NULL_HANDLE, second ? VK_NULL_HANDLE : p.fence);
    if (second) submit(&p, b, p.semaphores[0], VK_NULL_HANDLE, p.fence);
    usleep(alive_ms * 1000);
    const double before = watched(), kill = now_ms();
    if (!throughout) longest = 0;

    void (*const end_waits)(VkDevice) = (void (*)(VkDevice))vkGetDeviceProcAddr(p.device, "vkDeviceEndWaitsPS5WL");
    const VkFenceCreateInfo f = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence last;
    VK(vkCreateFence(p.device, &f, NULL, &last));
    VK(vkQueueSubmit(p.queue, 0, NULL, last));
    do {
        end_waits(p.device);
    } while (vkWaitForFences(p.device, 1, &last, VK_TRUE, 1000000) == VK_TIMEOUT && now_ms() - kill < 3000);
    VK(vkGetFenceStatus(p.device, last));
    VK(vkGetFenceStatus(p.device, p.fence));
    const bool did = p.words[1] == 1;
    vkDestroyFence(p.device, last, NULL);
    destroy(&p);
    const double gone = now_ms() - kill;
    char devices[4096];
    const int left = memory_by_device(devices, sizeof devices);
    usleep(100000);
    /* what the other one waited before the kill is not the kill's */
    const double wait = throughout ? watched() : watched() - (before > alive_ms / 2.0 ? before : 0);
    const bool good = wait <= FRAME_MS && gone <= 1000 && did == ran && gpu_early() == early && left == 1;
    printf("%s %s: gone after %.1f ms, its work %s, %u signals came early, the other program's longest frame %.1f ms\n", good ? "ok  " : "FAIL", name, gone,
           did ? "ran" : "was dropped", gpu_early() - early, wait);
    if (!good) _exit(1);
}

static void export_is(struct program *p, VkSemaphore semaphore, int *fd)
{
    const PFN_vkGetSemaphoreFdKHR get_fd = (PFN_vkGetSemaphoreFdKHR)vkGetDeviceProcAddr(p->device, "vkGetSemaphoreFdKHR");
    const VkSemaphoreGetFdInfoKHR info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR, .semaphore = semaphore, .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
    VK(get_fd(p->device, &info, fd));
}

static bool readable(int fd, int ms)
{
    struct pollfd f = {.fd = fd, .events = POLLIN};
    return fd < 0 || poll(&f, 1, ms) == 1;
}

/* A living program gets what it asked for: nothing before its vkSetEvent, everything after it. */
static void alive(void)
{
    struct program p = start_program();
    const VkCommandBuffer nothing = record(&p, 0, ""), held = record(&p, 1, "w0f1"), after = record(&p, 2, "f2"), again = record(&p, 3, "f3");
    int fd;

    /* both semaphores have been signalled and waited for before */
    for (int i = 0; i < 2; i++) {
        submit(&p, nothing, VK_NULL_HANDLE, p.semaphores[i], VK_NULL_HANDLE);
        submit(&p, nothing, p.semaphores[i], VK_NULL_HANDLE, p.fence);
        finish(&p);
    }
    watch();
    submit(&p, held, VK_NULL_HANDLE, p.semaphores[0], VK_NULL_HANDLE);
    submit(&p, after, p.semaphores[0], p.semaphores[1], VK_NULL_HANDLE);
    submit(&p, again, VK_NULL_HANDLE, p.semaphores[0], p.fence);        /* the same semaphore again */
    export_is(&p, p.semaphores[1], &fd);
    usleep(50000);
    CHECK(!p.words[1] && !p.words[2] && !p.words[3] && vkGetFenceStatus(p.device, p.fence) == VK_NOT_READY && !readable(fd, 0));
    VK(vkSetEvent(p.device, p.events[0]));
    finish(&p);
    CHECK(p.words[1] && p.words[2] && p.words[3] && readable(fd, 1000));
    if (fd >= 0) close(fd);
    submit(&p, nothing, p.semaphores[0], VK_NULL_HANDLE, p.fence);
    finish(&p);

    /* the event is set already; then reset by the host, and by the GPU */
    submit(&p, held, VK_NULL_HANDLE, VK_NULL_HANDLE, p.fence);
    finish(&p);
    for (int gpu = 0; gpu < 2; gpu++) {
        p.words[1] = 0;
        if (gpu) submit(&p, record(&p, 0, "r0"), VK_NULL_HANDLE, VK_NULL_HANDLE, p.fence), finish(&p);
        else VK(vkResetEvent(p.device, p.events[0]));
        submit(&p, held, VK_NULL_HANDLE, VK_NULL_HANDLE, p.fence);
        usleep(20000);
        CHECK(!p.words[1] && vkGetFenceStatus(p.device, p.fence) == VK_NOT_READY);
        VK(vkSetEvent(p.device, p.events[0]));
        finish(&p);
        CHECK(p.words[1]);
    }
    CHECK(watched() <= FRAME_MS);
    printf("ok   a living program's work, semaphores and exports wait for its vkSetEvent, the other program's longest frame %.1f ms\n", watched());

    /* host and GPU in turns: the command buffer shows the host an event before it waits for the other */
    VK(vkResetEvent(p.device, p.events[0]));
    const VkCommandBuffer turns = record(&p, 4, "s1w0r1r0w0f4");
    submit(&p, turns, VK_NULL_HANDLE, VK_NULL_HANDLE, p.fence);
    const double end = now_ms() + 2000;
    while (vkGetEventStatus(p.device, p.events[1]) != VK_EVENT_SET && now_ms() < end) usleep(100);
    VK(vkSetEvent(p.device, p.events[0]));
    while (vkGetEventStatus(p.device, p.events[0]) != VK_EVENT_RESET && now_ms() < end) usleep(100);
    VK(vkSetEvent(p.device, p.events[0]));
    finish(&p);
    CHECK(p.words[4]);
    puts("ok   the host and a command buffer take turns");
    destroy(&p);
}

int main(int argc, char **argv)
{
    void *const driver = argc == 2 ? dlopen(argv[1], RTLD_NOW) : NULL;
    if (!driver) fail(argc == 2 ? dlerror() : "usage", 0);
    alarm(60);
    setvbuf(stdout, NULL, _IOLBF, 0);
    get = (PFN_vkGetInstanceProcAddr)dlsym(driver, "vk_icdGetInstanceProcAddr");
    *(void **)&gpu_early = dlsym(driver, "ps5wl_radv_event_gpu_early");
    *(void **)&memory_by_device = dlsym(driver, "ps5wl_radv_memory_by_device");
    CHECK(get && gpu_early && memory_by_device);
    const PFN_vkCreateInstance create = (PFN_vkCreateInstance)get(NULL, "vkCreateInstance");
    const VkApplicationInfo a = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2};
    const VkInstanceCreateInfo i = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &a};
    VK(create(&i, NULL, &instance));
#define LOAD(name) CHECK((name = (PFN_##name)get(instance, #name)));
    CALLS(LOAD)
    uint32_t one = 1;
    VK(vkEnumeratePhysicalDevices(instance, &one, &physical));
    CHECK(one);

    pthread_t other;
    CHECK(!pthread_create(&other, NULL, draw, NULL));
    while (frames < 20) usleep(1000);

    killed("waits for an event", "w0f1", NULL, 200, true, false);
    killed("waits for an event, and more of its work for that", "w0", "f1", 200, true, false);
    killed("waits for an event the GPU resets first", "r0w0f1", NULL, 0, true, true);
    killed("the same, after others waited for it", "r0w0f1", NULL, 200, false, true);
    killed("waits for an event the GPU sets", "s0", "w0f1", 0, true, true);
    killed("waits for an event it sets itself", "r0s0w0f1", NULL, 0, true, true);
    alive();
    puts("radv-event-wait: PASS");
    fflush(stdout);
    _exit(0);                                   /* the other program never ends */
}
