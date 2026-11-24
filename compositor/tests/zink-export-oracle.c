/* E2: the REAL gpud path of the zero-copy presenter on the console, no guest,
 * no LKL core, no compositor scene.
 *
 *   in-process gpud (vrend over Zink over RADV) + Venus direct pool
 *   -> a vtest client creates a virgl 3D resource WITH the SCANOUT bind and
 *      one WITHOUT, renders into both with an actual virgl CLEAR stream
 *   -> SCANOUT_EXPORT (0x10B) of the live GL texture (Mesa GL interop),
 *      validated descriptor, handle stability, no export for the plain one
 *   -> ps5wl_gpud_scanout_acquire(handle, desc) (forged descriptors refused),
 *      the compositor's exact sceKernelMapDirectMemory(physical) mapping
 *   -> a SEPARATE VkDevice (the compositor's) imports that mapping as a
 *      VkImage with the exported VkImageCreateInfo and reads the GPU-written
 *      pixels in place; a second clear is seen through the SAME import
 *   -> release order: SCANOUT_RELEASE first (slice must stay pinned by the
 *      compositor ticket), then ticket release (slice returns to the pool).
 *
 * This is the proof that the image gpud exports is the guest-rendered GL
 * texture itself, not a copy: it never reads or copies pixels on the
 * producer side. Exit goes through the compositor's ps5_process_exit. */
#define _POSIX_C_SOURCE 200809L
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <wlr/render/vulkan.h>
#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include "ps5.h"
#include "ps5log.h"
#include "ps5wl_gpu_budget.h"
#include "ps5wl_gpud.h"
#include "ps5wl_venus_direct.h"
#include "vk_internal_exts.h"
#include "tiling.h"
#include "zc_scanout.h"
#include "zc_desc.h"
#include <drm_fourcc.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/pass.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/util/log.h>

extern PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance, const char *);

#define LOG(...) ps5log(__VA_ARGS__)
#define VTEST_PATH "/system_tmp/ps5wl-zc-oracle-vtest"
#define RENDER_PATH "/system_tmp/ps5wl-zc-oracle-render"
#define W 1920u
#define H 1080u
#define DESC_WORDS 23u
#define LOGPORT 9651
#define WAIT_MS 60000

#define VCMD_RESOURCE_UNREF 3u
#define VCMD_CREATE_RENDERER 8u
#define VCMD_PING 10u
#define VCMD_PROTOCOL_VERSION 11u
#define VCMD_GET_PARAM 15u
#define VCMD_CONTEXT_INIT 17u
#define VCMD_SYNC_CREATE 19u
#define VCMD_SYNC_WAIT 23u
#define VCMD_SUBMIT_CMD2 24u
#define VCMD_RESOURCE_CREATE_GLOBAL 0x102u
#define VCMD_PARAM_SCANOUT 0x10a4u
#define VCMD_SCANOUT_EXPORT 0x10bu
#define VCMD_SCANOUT_RELEASE 0x10cu

#define BIND_RENDER_TARGET (1u << 1)
#define BIND_SAMPLER_VIEW (1u << 3)
#define BIND_SCANOUT (1u << 18)
#define BIND_SHARED (1u << 20)
#define VIRGL_FORMAT_B8G8R8X8 2u

#define CCMD_CREATE_OBJECT 1u
#define CCMD_SET_FRAMEBUFFER_STATE 5u /* VIRGL_CCMD_SET_FRAMEBUFFER_STATE */
#define CCMD_CLEAR 7u                  /* VIRGL_CCMD_CLEAR */
#define OBJECT_SURFACE 8u              /* VIRGL_OBJECT_SURFACE */
#define CMD0(cmd, obj, len) ((cmd) | ((obj) << 8) | ((len) << 16))

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; LOG("E2 FAIL: " __VA_ARGS__); } \
    else LOG("E2 ok: " __VA_ARGS__); } while (0)

static int dial(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    strncpy(addr.sun_path, VTEST_PATH, sizeof(addr.sun_path) - 1);
    if (fd < 0 || connect(fd, (struct sockaddr *)&addr, sizeof(addr))) {
        if (fd >= 0) close(fd);
        return -1;
    }
    return fd;
}
static int send_all(int fd, const void *data, size_t size) {
    const char *p = data;
    while (size) {
        ssize_t n = send(fd, p, size, MSG_NOSIGNAL);
        if (n <= 0) return -1;
        p += n; size -= (size_t)n;
    }
    return 0;
}
static int recv_all(int fd, void *data, size_t size) {
    char *p = data;
    while (size) {
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        if (poll(&pfd, 1, WAIT_MS) != 1) return -1;
        ssize_t n = recv(fd, p, size, 0);
        if (n <= 0) return -1;
        p += n; size -= (size_t)n;
    }
    return 0;
}
static int cmd(int fd, uint32_t command, const uint32_t *words, uint32_t n) {
    uint32_t header[2] = {n, command};
    if (send_all(fd, header, sizeof(header))) return -1;
    return n ? send_all(fd, words, n * 4u) : 0;
}
static int reply(int fd, uint32_t command, uint32_t *out, uint32_t max) {
    uint32_t header[2];
    if (recv_all(fd, header, sizeof(header)) || header[1] != command || header[0] > max) return -1;
    return header[0] ? recv_all(fd, out, header[0] * 4u) : 0;
}
static int call(int fd, uint32_t command, const uint32_t *words, uint32_t n,
                uint32_t *out, uint32_t max, uint32_t *got) {
    uint32_t header[2];
    if (cmd(fd, command, words, n)) return -1;
    if (recv_all(fd, header, sizeof(header)) || header[1] != command || header[0] > max) return -1;
    if (header[0] && recv_all(fd, out, header[0] * 4u)) return -1;
    if (got) *got = header[0];
    return 0;
}
static int recv_sync_fd(int fd) {
    char byte;
    union { struct cmsghdr align; char buf[CMSG_SPACE(sizeof(int))]; } control;
    struct iovec iov = {&byte, 1};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1,
                         .msg_control = control.buf, .msg_controllen = sizeof(control.buf)};
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    if (poll(&pfd, 1, WAIT_MS) != 1 || recvmsg(fd, &msg, 0) != 1) return -1;
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    if (!c || c->cmsg_type != SCM_RIGHTS || c->cmsg_len != CMSG_LEN(sizeof(int))) return -1;
    int out;
    memcpy(&out, CMSG_DATA(c), sizeof(out));
    return out;
}


#define TARGET_BYTES (10u * 1024u * 1024u)
struct target { struct wlr_buffer base; void *pixels; };
static void target_destroy(struct wlr_buffer *base) { wlr_buffer_finish(base); }
static bool target_host(struct wlr_buffer *base, struct wlr_host_memory_attributes *attributes) {
    struct target *t = wl_container_of(base, t, base);
    *attributes = (struct wlr_host_memory_attributes){.data = t->pixels,
        .size = TARGET_BYTES, .format = DRM_FORMAT_XRGB8888, .scanout = true};
    return true;
}
static const struct wlr_buffer_impl target_impl = {.destroy = target_destroy, .get_host_memory = target_host};

/* Sample `texture` over the whole target and compare every pixel against
 * `expected`, an XRGB8888 word (0xAARRGGBB: red 0xffff0000, blue 0xff0000ff);
 * +-1 per channel for the renderer's UNORM rounding. */
static int render_check(struct wlr_renderer *renderer, struct target *t,
                        struct wlr_texture *texture, uint32_t expected) {
    struct wlr_color_transform *linear = wlr_color_transform_init_linear_to_inverse_eotf(
        WLR_COLOR_TRANSFER_FUNCTION_EXT_LINEAR);
    if (!linear) return 1;
    struct wlr_render_pass *pass = wlr_renderer_begin_buffer_pass(renderer, &t->base,
        &(struct wlr_buffer_pass_options){.color_transform = linear});
    if (!pass) { wlr_color_transform_unref(linear); return 1; }
    wlr_render_pass_add_rect(pass, &(struct wlr_render_rect_options){
        .box = {0, 0, W, H}, .color = {0, 0, 0, 1}, .blend_mode = WLR_RENDER_BLEND_MODE_NONE});
    wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
        .texture = texture, .dst_box = {0, 0, W, H},
        .filter_mode = WLR_SCALE_FILTER_NEAREST, .blend_mode = WLR_RENDER_BLEND_MODE_NONE,
        .transfer_function = WLR_COLOR_TRANSFER_FUNCTION_EXT_LINEAR});
    bool submitted = wlr_render_pass_submit(pass);
    /* the renderer submits host-memory targets without a CPU wait: complete the render before reading the target */
    if (submitted) submitted = wlr_vk_renderer_host_wait(renderer, wlr_vk_renderer_host_submit_point(renderer), 2000000000ull);
    wlr_color_transform_unref(linear);
    if (!submitted) return 1;
    size_t bad = 0;
    for (unsigned y = 0; y < H; ++y) for (unsigned x = 0; x < W; ++x) {
        size_t offset = (y / 128) * (128 * W) + (x / 512) * 65536 + tile_offset(x % 512, y % 128);
        uint32_t actual = ((uint32_t *)t->pixels)[offset];
        unsigned delta = 0;
        for (unsigned shift = 0; shift < 24; shift += 8) {
            int difference = (int)((actual >> shift) & 255) - (int)((expected >> shift) & 255);
            if ((unsigned)abs(difference) > delta) delta = (unsigned)abs(difference);
        }
        if (delta > 1) {
            if (bad < 4) LOG("E2 render mismatch x=%u y=%u actual=%08x expected=%08x", x, y, actual, expected);
            ++bad;
        }
    }
    LOG("E2 render pass pixels=%u mismatches=%zu", W * H, bad);
    return bad != 0;
}

static uint32_t f32(float v) { uint32_t u; memcpy(&u, &v, 4); return u; }

/* One fenced virgl submit: surface over `res`, bind it, clear to rgba. */
static int clear_resource(int fd, uint32_t sync, uint64_t value, uint32_t res,
                          uint32_t surface, bool create_surface, const float rgba[4]) {
    uint32_t cmds[32], n = 0;
    if (create_surface) {
        cmds[n++] = CMD0(CCMD_CREATE_OBJECT, OBJECT_SURFACE, 5);
        cmds[n++] = surface;      /* object handle */
        cmds[n++] = res;          /* resource */
        cmds[n++] = VIRGL_FORMAT_B8G8R8X8;
        cmds[n++] = 0;            /* level */
        cmds[n++] = 0;            /* first layer << 16 | last layer */
    }
    cmds[n++] = CMD0(CCMD_SET_FRAMEBUFFER_STATE, 0, 3);
    cmds[n++] = 1;                /* one colour buffer */
    cmds[n++] = 0;                /* no depth */
    cmds[n++] = surface;
    cmds[n++] = CMD0(CCMD_CLEAR, 0, 8);
    cmds[n++] = 1u << 2;          /* PIPE_CLEAR_COLOR0 */
    for (unsigned i = 0; i < 4; i++) cmds[n++] = f32(rgba[i]);
    cmds[n++] = 0; cmds[n++] = 0; /* depth (double) */
    cmds[n++] = 0;                /* stencil */
    uint32_t msg[1 + 8 + 32 + 3], m = 0;
    msg[m++] = 1;                 /* one batch */
    uint32_t base = 1 + 8, sync_off = base + n;
    msg[m++] = 1;                 /* VCMD_SUBMIT_CMD2_FLAG_RING_IDX */
    msg[m++] = base; msg[m++] = n;
    msg[m++] = sync_off; msg[m++] = 1;
    msg[m++] = 0; msg[m++] = 0; msg[m++] = 0;
    memcpy(&msg[m], cmds, n * 4u); m += n;
    msg[m++] = sync; msg[m++] = (uint32_t)value; msg[m++] = (uint32_t)(value >> 32);
    if (cmd(fd, VCMD_SUBMIT_CMD2, msg, m)) return -1;
    /* GPU completion: the vrend fence callback signals the timeline. */
    uint32_t wait[5] = {0, WAIT_MS, sync, (uint32_t)value, (uint32_t)(value >> 32)};
    uint32_t none[1];
    if (cmd(fd, VCMD_SYNC_WAIT, wait, 5)) return -1;
    if (reply(fd, VCMD_SYNC_WAIT, none, 0)) return -1;
    int waitfd = recv_sync_fd(fd);
    if (waitfd < 0) return -1;
    struct pollfd pfd = {.fd = waitfd, .events = POLLIN};
    int ready = poll(&pfd, 1, WAIT_MS);
    close(waitfd);
    return ready == 1 ? 0 : -1;
}

struct vk {
    PFN_vkGetInstanceProcAddr get;
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    PFN_vkDestroyInstance destroy_instance;
    PFN_vkDestroyDevice destroy_device;
    PFN_vkCreateImage create_image;
    PFN_vkDestroyImage destroy_image;
    PFN_vkGetImageMemoryRequirements requirements;
    PFN_vkGetMemoryHostPointerPropertiesEXT host_props;
    PFN_vkAllocateMemory allocate;
    PFN_vkFreeMemory free_memory;
    PFN_vkBindImageMemory bind;
    PFN_vkTransitionImageLayout transition;
    PFN_vkCopyImageToMemory copy_out;
    size_t host_alignment;
};
#define LOADVK(field, name) do { v->field = (PFN_vk##name)v->get(v->instance, "vk" #name); \
    if (!v->field) { LOG("E2 missing vk%s", #name); return -1; } } while (0)
static int vk_open(struct vk *v) {
    v->get = vk_icdGetInstanceProcAddr;
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)v->get(NULL, "vkCreateInstance");
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                             .pApplicationName = "ps5wl-E2-importer", .apiVersion = VK_API_VERSION_1_4};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    if (!create || create(&ici, NULL, &v->instance)) return -1;
    LOADVK(destroy_instance, DestroyInstance);
    PFN_vkEnumeratePhysicalDevices enumerate =
        (PFN_vkEnumeratePhysicalDevices)v->get(v->instance, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties2 props2 =
        (PFN_vkGetPhysicalDeviceProperties2)v->get(v->instance, "vkGetPhysicalDeviceProperties2");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties qfp =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)v->get(v->instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkCreateDevice create_device = (PFN_vkCreateDevice)v->get(v->instance, "vkCreateDevice");
    uint32_t count = 1;
    if (!enumerate || !props2 || !qfp || !create_device || enumerate(v->instance, &count, &v->physical)) return -1;
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT hp = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 pp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &hp};
    props2(v->physical, &pp);
    v->host_alignment = (size_t)hp.minImportedHostPointerAlignment;
    uint32_t families = 0;
    qfp(v->physical, &families, NULL);
    float priority = 1;
    VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &priority};
    const char *extensions[] = {VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME};
    VkPhysicalDeviceVulkan14Features features = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES, .hostImageCopy = VK_TRUE};
    VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &features,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
        .enabledExtensionCount = 1, .ppEnabledExtensionNames = extensions};
    if (create_device(v->physical, &dci, NULL, &v->device)) return -1;
    LOADVK(destroy_device, DestroyDevice);
    LOADVK(create_image, CreateImage);
    LOADVK(destroy_image, DestroyImage);
    LOADVK(requirements, GetImageMemoryRequirements);
    LOADVK(host_props, GetMemoryHostPointerPropertiesEXT);
    LOADVK(allocate, AllocateMemory);
    LOADVK(free_memory, FreeMemory);
    LOADVK(bind, BindImageMemory);
    LOADVK(transition, TransitionImageLayout);
    LOADVK(copy_out, CopyImageToMemory);
    return 0;
}

struct import {
    VkImage image;
    VkDeviceMemory memory;
};
/* Exactly the compositor's import: exported VkImageCreateInfo, host-pointer
 * memory over the physical mapping, dedicated to the image. */
static int vk_import(struct vk *v, const uint32_t *d, void *host, size_t extent,
                     struct import *out) {
    VkExternalMemoryImageCreateInfo external = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    struct wsi_image_create_info wsi = {.sType = VK_STRUCTURE_TYPE_WSI_IMAGE_CREATE_INFO_MESA,
        .pNext = &external, .scanout = true};
    VkImageCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &wsi,
        .flags = d[13], .imageType = VK_IMAGE_TYPE_2D, .format = d[11],
        .extent = {W, H, 1}, .mipLevels = d[8], .arrayLayers = d[9],
        .samples = d[10], .tiling = d[14], .usage = d[12],
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    if (v->create_image(v->device, &info, NULL, &out->image)) return -1;
    VkMemoryRequirements req;
    v->requirements(v->device, out->image, &req);
    VkMemoryHostPointerPropertiesEXT props = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (v->host_props(v->device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host, &props) ||
        req.size > extent || ((uintptr_t)host % req.alignment) ||
        !(req.memoryTypeBits & props.memoryTypeBits)) {
        LOG("E2 import requirements: size=%" PRIu64 " extent=%zu align=%" PRIu64 " bits=%#x/%#x",
            req.size, extent, req.alignment, req.memoryTypeBits, props.memoryTypeBits);
        return -1;
    }
    VkMemoryDedicatedAllocateInfo dedicated = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = out->image};
    VkImportMemoryHostPointerInfoEXT import = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, .pNext = &dedicated,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = host};
    VkMemoryAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &import,
        .allocationSize = extent,
        .memoryTypeIndex = (uint32_t)__builtin_ctz(req.memoryTypeBits & props.memoryTypeBits)};
    if (v->allocate(v->device, &alloc, NULL, &out->memory)) return -1;
    return v->bind(v->device, out->image, out->memory, 0) ? -1 : 0;
}
/* Count pixels differing from `expected` (R8G8B8A8 little-endian word). */
static long vk_compare(struct vk *v, struct import *im, uint32_t expected, uint32_t *scratch) {
    memset(scratch, 0xcc, (size_t)W * H * 4);
    VkImageToMemoryCopy region = {.sType = VK_STRUCTURE_TYPE_IMAGE_TO_MEMORY_COPY,
        .pHostPointer = scratch, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {W, H, 1}};
    VkCopyImageToMemoryInfo copy = {.sType = VK_STRUCTURE_TYPE_COPY_IMAGE_TO_MEMORY_INFO,
        .srcImage = im->image, .srcImageLayout = VK_IMAGE_LAYOUT_GENERAL,
        .regionCount = 1, .pRegions = &region};
    if (v->copy_out(v->device, &copy)) return -1;
    long bad = 0;
    for (size_t i = 0; i < (size_t)W * H; i++) {
        /* X8 resources: alpha is whatever the GPU wrote; compare colour. */
        if ((scratch[i] & 0x00ffffffu) != (expected & 0x00ffffffu)) {
            if (bad < 4) LOG("E2 pixel %zu expected=%08x got=%08x", i, expected, scratch[i]);
            bad++;
        }
    }
    return bad;
}

int main(void) {
    if (ps5log_init("ps5wl-zink-export", LOGPORT)) {
        ps5_safety_identify();
        ps5_process_exit(1);
    }
    LOG("E2 main entered pid=%d logport=%d", getpid(), LOGPORT);
    struct ps5_app_info app_info = {0};
    int app_info_rc = sceKernelGetAppInfo(getpid(), &app_info);
    int running_app = sceSystemServiceGetAppIdOfRunningBigApp();
    ps5_safety_identify();
    if (app_info_rc || running_app <= 0 || app_info.app_id != (uint32_t)running_app) {
        LOG("E2 refuses non-foreground process (VideoOut safety)");
        ps5log_flush_wait(1000);
        ps5_process_exit(1);
    }
    if (ps5log_wait_client(5000)) {
        LOG("E2 no prearmed collector in 5 s; refusing GPU allocation");
        ps5log_flush_wait(1000);
        ps5_process_exit(1);
    }
    int64_t direct_pool = sceKernelGetDirectMemorySize(), free_start = 0;
    size_t direct_free = 0;
    int free_rc = direct_pool <= 0 ? -EINVAL :
        sceKernelAvailableDirectMemorySize(0, direct_pool, 0x4000, &free_start, &direct_free);
    if (free_rc || ps5wl_gpu_budget_configure(UINT64_C(409) << 20, direct_free, UINT64_C(512) << 20)) {
        LOG("E2 native GPU budget refused pool=%lld free=%zu query=%d", (long long)direct_pool,
            direct_free, free_rc);
        ps5log_flush_wait(1000);
        ps5_process_exit(1);
    }

    struct vk vk = {0};
    struct import imported = {0}, imported_plain = {0};
    struct wlr_renderer *renderer = NULL;
    struct wlr_buffer *zbuffer = NULL;
    struct wlr_texture *ztexture = NULL;
    struct target target = {0};
    bool target_allocated = false, target_ready = false;
    int64_t target_physical_saved = 0;
    void *mapped = NULL;
    size_t extent = 0;
    struct ps5wl_gpud_scanout_ticket *ticket = NULL;
    uint32_t *scratch = malloc((size_t)W * H * 4);
    int fd = -1, started = 0;
    bool pool = false;

    /* Direct pool with a stand-in registration handle: the oracle has no core
     * to export it to; the allocator only needs a nonzero registered handle. */
    int rc = ps5wl_venus_prepare(64u << 20, 1u << 30, ps5log);
    CHECK(!rc, "Venus direct pool prepared rc=%d", rc);
    if (rc) goto done;
    pool = true;
    CHECK(!ps5wl_venus_register(1), "pool registered");
    size_t length0 = 0, free0 = 0;
    ps5wl_venus_capacity(&length0, &free0);

    struct ps5wl_gpud_config config = {.vtest_path = VTEST_PATH, .render_path = RENDER_PATH};
    rc = ps5wl_gpud_start(&config);
    CHECK(!rc, "gpud started rc=%d", rc);
    if (rc) goto done;
    started = 1;
    rc = ps5wl_gpud_require_virgl();
    CHECK(!rc, "virgl (Zink over RADV) initialized rc=%d", rc);
    if (rc) goto done;
    CHECK(!vk_open(&vk), "importer VkDevice created (separate from Zink's)");
    if (!vk.device || !scratch) goto done;

    fd = dial();
    CHECK(fd >= 0, "vtest client connected");
    if (fd < 0) goto done;
    {
        char name[] = "zc-oracle";
        uint32_t header[2] = {sizeof(name), VCMD_CREATE_RENDERER};
        CHECK(!send_all(fd, header, 8) && !send_all(fd, name, sizeof(name)), "CREATE_RENDERER");
        uint32_t out[8], got = 0, w = 4;
        CHECK(!call(fd, VCMD_PROTOCOL_VERSION, &w, 1, out, 8, &got) && got == 1, "PROTOCOL_VERSION");
        uint32_t param = VCMD_PARAM_SCANOUT;
        CHECK(!call(fd, VCMD_GET_PARAM, &param, 1, out, 8, &got) && got == 2 && out[0] && out[1] == 1,
              "GET_PARAM(0x10A4) says 3D scanout export is implemented (valid=%u value=%u)", out[0], out[1]);
        uint32_t cap = 2;
        CHECK(!cmd(fd, VCMD_CONTEXT_INIT, &cap, 1), "CONTEXT_INIT virgl2");
        CHECK(!call(fd, VCMD_PING, NULL, 0, out, 8, &got), "context created (PING)");
        uint32_t sync_args[2] = {0, 0}, sync = 0;
        CHECK(!call(fd, VCMD_SYNC_CREATE, sync_args, 2, out, 8, &got) && got == 1, "SYNC_CREATE");
        sync = out[0];

        /* Resource 1: scanout-bound; resource 2: same shape, no SCANOUT bind. */
        uint32_t scan_args[11] = {1, 2, VIRGL_FORMAT_B8G8R8X8,
            BIND_RENDER_TARGET | BIND_SAMPLER_VIEW | BIND_SCANOUT | BIND_SHARED, W, H, 1, 1, 0, 0, 0};
        uint32_t plain_args[11] = {2, 2, VIRGL_FORMAT_B8G8R8X8,
            BIND_RENDER_TARGET | BIND_SAMPLER_VIEW, W, H, 1, 1, 0, 0, 0};
        CHECK(!call(fd, VCMD_RESOURCE_CREATE_GLOBAL, scan_args, 11, out, 8, &got) && !out[0],
              "scanout resource created (status=%u)", out[0]);
        CHECK(!call(fd, VCMD_RESOURCE_CREATE_GLOBAL, plain_args, 11, out, 8, &got) && !out[0],
              "plain resource created (status=%u)", out[0]);
        const float green[4] = {0, 1, 0, 1}, red[4] = {1, 0, 0, 1};
        CHECK(!clear_resource(fd, sync, 1, 1, 100, true, green), "virgl CLEAR green on resource 1 retired");
        CHECK(!clear_resource(fd, sync, 2, 2, 101, true, green), "virgl CLEAR green on resource 2 retired");

        uint32_t ex[2 + 2 + DESC_WORDS] = {0}, exn = 0;
        uint32_t id = 2;
        CHECK(!call(fd, VCMD_SCANOUT_EXPORT, &id, 1, ex, 4 + DESC_WORDS, &exn) && ex[0] != 0,
              "non-scanout resource is refused by SCANOUT_EXPORT (status=%u)", ex[0]);
        id = 1;
        memset(ex, 0, sizeof(ex));
        CHECK(!call(fd, VCMD_SCANOUT_EXPORT, &id, 1, ex, 4 + DESC_WORDS, &exn) && !ex[0] &&
              ex[1] == DESC_WORDS + 2 && exn == 4 + DESC_WORDS,
              "SCANOUT_EXPORT of the live GL texture (status=%u words=%u)", ex[0], ex[1]);
        if (ex[0]) goto done;
        uint64_t handle = (uint64_t)ex[2] | ((uint64_t)ex[3] << 32);
        uint32_t *d = &ex[4];
        uint64_t physical = (uint64_t)d[0] | ((uint64_t)d[1] << 32);
        extent = (size_t)((uint64_t)d[2] | ((uint64_t)d[3] << 32));
        LOG("E2 export handle=%#llx phys=%#llx extent=%zu align=%#x %ux%u format=%u usage=%#x flags=%#x tiling=%u",
            (unsigned long long)handle, (unsigned long long)physical, extent, d[4], d[5], d[6], d[11], d[12], d[13], d[14]);
        CHECK(ps5_zc_desc_check(d, W, H) == 0, "compositor descriptor validation accepts it (reason=%u)", ps5_zc_desc_check(d, W, H));
        CHECK(d[5] == W && d[6] == H && d[7] == 1 && d[8] == 1 && d[9] == 1 && d[10] == 1 &&
              (d[11] == VK_FORMAT_R8G8B8A8_UNORM || d[11] == VK_FORMAT_B8G8R8A8_UNORM) &&
              d[14] == VK_IMAGE_TILING_OPTIMAL && (d[13] & VK_IMAGE_CREATE_ALIAS_BIT) &&
              (d[12] & VK_IMAGE_USAGE_SAMPLED_BIT) && !(physical & 0x3fff) && extent && !(extent & 0x3fff) &&
              d[15] == 0xffffffffu && d[16] == 0x00ffffffu && d[17] == 1 && (d[22] & 1u),
              "descriptor is the exported VkImageCreateInfo of a direct-pool image");
        uint32_t again[2 + 2 + DESC_WORDS] = {0}, again_n = 0;
        id = 1;
        CHECK(!call(fd, VCMD_SCANOUT_EXPORT, &id, 1, again, 4 + DESC_WORDS, &again_n) && !again[0] &&
              again[2] == ex[2] && again[3] == ex[3] && !memcmp(&again[4], d, DESC_WORDS * 4),
              "second export of the same live resource returns the same handle/descriptor");

        /* Authentication: a forged or stale descriptor never reaches the SDK map. */
        uint32_t forged[DESC_WORDS];
        memcpy(forged, d, sizeof(forged));
        forged[0] ^= 0x4000u;
        struct ps5wl_gpud_scanout_ticket *bad = NULL;
        CHECK(ps5wl_gpud_scanout_acquire(handle, forged, DESC_WORDS, &bad) != 0 && !bad,
              "forged physical address refused by acquire");
        CHECK(ps5wl_gpud_scanout_acquire(handle + 1, d, DESC_WORDS, &bad) != 0 && !bad,
              "unknown handle refused by acquire");
        rc = ps5wl_gpud_scanout_acquire(handle, d, DESC_WORDS, &ticket);
        CHECK(!rc && ticket, "acquire with the exact descriptor returns a ticket (rc=%d)", rc);
        if (rc) goto done;
        rc = sceKernelMapDirectMemory(&mapped, extent, 0x33, 0, (intptr_t)physical, d[4]);
        CHECK(!rc && mapped, "compositor mapping of the exported physical range rc=%#x", rc);
        if (rc || !mapped) goto done;
        CHECK(!vk_import(&vk, d, mapped, extent, &imported),
              "separate VkDevice imports the exported memory as the exported VkImage");
        if (!imported.image) goto done;
        VkHostImageLayoutTransitionInfo tr = {.sType = VK_STRUCTURE_TYPE_HOST_IMAGE_LAYOUT_TRANSITION_INFO,
            .image = imported.image, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        /* After the writes: the compositor's first use of a foreign image. */
        CHECK(!vk.transition(vk.device, 1, &tr), "importer UNDEFINED->GENERAL after the guest wrote");
        long bad_px = vk_compare(&vk, &imported, 0xff00ff00u, scratch);
        CHECK(bad_px == 0, "importer reads the GPU-written green frame in place: %u pixels, mismatches=%ld",
              W * H, bad_px);
        CHECK(!clear_resource(fd, sync, 3, 1, 100, false, red), "virgl CLEAR red on the same resource retired");
        bad_px = vk_compare(&vk, &imported, 0xff0000ffu, scratch);
        CHECK(bad_px == 0, "SAME import sees the next frame without a re-export: mismatches=%ld", bad_px);

        /* E2a ends: the manual importer goes away; the core reference alone
         * keeps the exported image alive for the compositor's real code path. */
        vk.destroy_image(vk.device, imported.image, NULL);
        vk.free_memory(vk.device, imported.memory, NULL);
        memset(&imported, 0, sizeof(imported));
        int unmap = sceKernelMunmap(mapped, extent);
        CHECK(!unmap, "manual importer unmap rc=%#x", unmap);
        if (!unmap) mapped = NULL;
        ps5wl_gpud_scanout_release(ticket);
        ticket = NULL;

        /* E2b: the compositor's own code. ps5_zc_buffer_create is what the
         * ps5_zc_scanout global runs for every image (acquire, SDK map,
         * wlr_buffer); wlroots' patched Vulkan renderer imports it as a
         * texture and a render pass samples it into a host-memory target. */
        wlr_log_init(WLR_DEBUG, NULL);
        setenv("PS5WL_RENDERER", "vulkan", 1);
        bool gpu = false;
        renderer = ps5_renderer_create(&gpu);
        CHECK(renderer && gpu, "compositor Vulkan renderer created");
        if (!renderer || !gpu) goto done;
        int64_t target_physical = 0;
        rc = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), TARGET_BYTES,
                                           0x200000, 12, &target_physical);
        CHECK(!rc, "render target direct allocation rc=%#x", rc);
        if (rc) goto done;
        target_allocated = true;
        target_physical_saved = target_physical;
        rc = sceKernelMapDirectMemory(&target.pixels, TARGET_BYTES, 0x33, 0, target_physical, 0x200000);
        CHECK(!rc && target.pixels, "render target mapped rc=%#x", rc);
        if (rc) goto done;
        memset(target.pixels, 0xa5, TARGET_BYTES);
        wlr_buffer_init(&target.base, &target_impl, W, H);
        target_ready = true;

        int err = 0;
        zbuffer = ps5_zc_buffer_create(handle, d, DESC_WORDS, W, H, &err);
        CHECK(zbuffer != NULL, "ps5_zc_buffer_create: validated acquire + SDK map + wlr_buffer (err=%d)", err);
        if (!zbuffer) goto done;
        ztexture = wlr_texture_from_buffer(renderer, zbuffer);
        CHECK(ztexture != NULL, "wlroots imports the guest-rendered image as a sampled texture");
        if (!ztexture) goto done;
        CHECK(render_check(renderer, &target, ztexture, 0xffff0000u) == 0,
              "wlroots render pass samples the red frame GPU-written by the guest's clear");
        const float blue[4] = {0, 0, 1, 1};
        CHECK(!clear_resource(fd, sync, 4, 1, 100, false, blue), "virgl CLEAR blue retired");
        CHECK(render_check(renderer, &target, ztexture, 0xff0000ffu) == 0,
              "same texture, next frame: wlroots samples blue with no re-import");

        size_t length1 = 0, free1 = 0;
        ps5wl_venus_capacity(&length1, &free1);
        LOG("E2 pool free before=%zu with image live=%zu", free0, free1);
        CHECK(free1 < free0, "the image lives in the direct pool (pool free dropped)");

        /* Core release first: the compositor's ticket alone must keep it pinned. */
        uint32_t rel[2] = {(uint32_t)handle, (uint32_t)(handle >> 32)};
        CHECK(!call(fd, VCMD_SCANOUT_RELEASE, rel, 2, out, 8, &got) && !out[0],
              "SCANOUT_RELEASE (core reference) status=%u", out[0]);
        CHECK(!cmd(fd, VCMD_RESOURCE_UNREF, &id, 1), "resource 1 UNREF sent");
        CHECK(render_check(renderer, &target, ztexture, 0xff0000ffu) == 0,
              "after core release + guest UNREF the compositor ticket still pins the pixels");
        size_t length2 = 0, free2 = 0;
        ps5wl_venus_capacity(&length2, &free2);
        CHECK(free2 < free0, "pool slice still held while the compositor ticket lives");

        /* Compositor teardown order: texture (VkImage/VkMemory), buffer (unmap, ticket). */
        wlr_texture_destroy(ztexture);
        ztexture = NULL;
        wlr_buffer_drop(zbuffer);
        zbuffer = NULL;
    }
done:
    if (ztexture) wlr_texture_destroy(ztexture);
    if (zbuffer) wlr_buffer_drop(zbuffer);
    if (target_ready) wlr_buffer_drop(&target.base);
    if (renderer) { wlr_renderer_destroy(renderer); ps5_renderer_finish(); }
    if (target.pixels) { int r = sceKernelMunmap(target.pixels, TARGET_BYTES); LOG("E2 target unmap rc=%#x", r); if (r) target_allocated = false; }
    if (target_allocated) { int r = sceKernelReleaseDirectMemory(target_physical_saved, TARGET_BYTES); LOG("E2 target release rc=%#x", r); }
    if (imported.image) vk.destroy_image(vk.device, imported.image, NULL);
    if (imported.memory) vk.free_memory(vk.device, imported.memory, NULL);
    if (imported_plain.image) vk.destroy_image(vk.device, imported_plain.image, NULL);
    if (mapped) { int r = sceKernelMunmap(mapped, extent); LOG("E2 cleanup unmap rc=%#x", r); }
    if (ticket) ps5wl_gpud_scanout_release(ticket);
    if (fd >= 0) close(fd);
    if (vk.device) vk.destroy_device(vk.device, NULL);
    if (vk.instance) vk.destroy_instance(vk.instance, NULL);
    free(scratch);
    if (started) {
        int stopped = ps5wl_gpud_stop(20000);
        CHECK(!stopped, "gpud drained after every export reference left (rc=%d)", stopped);
        if (!stopped && pool) {
            size_t length2 = 0, free2 = 0;
            ps5wl_venus_capacity(&length2, &free2);
            CHECK(free2 == free0, "pool slice returned after both references left: free=%zu expected=%zu",
                  free2, free0);
        }
    }
    if (pool) {
        /* Same order as the session's HALT path: registration first, then the
         * reservation; a live slice would make both refuse (and is a FAIL). */
        int unreg = ps5wl_venus_unregister(1);
        int release = unreg ? unreg : ps5wl_venus_release(true);
        CHECK(!unreg && !release, "pool unregistered and released (unregister=%d release=%d)", unreg, release);
    }
    LOG("E2 RESULT %s failures=%d", failures ? "FAIL" : "PASS", failures);
    ps5_safety_identify();
    ps5log_flush_wait(1000);
    ps5_process_exit(failures ? 1 : 0);
    return failures ? 1 : 0;
}
