/* The image a Vulkan program draws, read where it lies: over guest pages, by OpenGL (KWin samples it, vrend_venus_import_alias) and by a second Vulkan program
 * that was given it (gamescope, a capture tool), which can also draw in it.  The formats and sizes programs have, every pixel its own value, several frames
 * through the same imports: nothing is copied and nothing is imported again.  And a game's memory budget has what the driver holds for it.
 * Vulkan is lavapipe and OpenGL is Zink on it.  Exits 77 when one of them cannot be used. */
#define _GNU_SOURCE
#include "guest-pages-gl.h"
#include "venus-wire.h"
#include "virgl_resource.h"
#include "vkr_context.h"

#include <vulkan/vulkan.h>

void vrend_renderer_set_venus_wait(int (*wait)(int fd, uint32_t guest_id));

#define BLOB 0x80000010u        /* the image's pages, in both Venus contexts and OpenGL */
#define PIXELS 0x80000011u      /* a program's packed copy */
#define REPLY 0x80000012u
#define IMAGE 0x7001u
#define IMAGE_MEMORY 0x7002u
#define BUFFER 0x7003u
#define BUFFER_MEMORY 0x7004u
enum { VIEW = 20, TARGET = 21, VERTICES = 22, SURFACE = 1, BLEND, DSA, RASTER, ELEMENTS, VS, FS, SAMPLER, SAMPLER_VIEW };

/* in RADV's place (Mesa 0220, 0194) */
static uint64_t driver_bytes;
__attribute__((visibility("default"))) uint64_t ps5wl_radv_context_bytes(uint32_t ctx) { return ctx == 300 ? driver_bytes : 0; }
__attribute__((visibility("default"))) int ps5wl_radv_memory_direct(VkDeviceMemory memory, uint64_t *physical, uint64_t *size)
{
    (void)memory; (void)physical; (void)size;
    return -1;
}

static void retire(uint32_t ctx, uint32_t ring, uint64_t fence) { (void)ctx; (void)ring; (void)fence; }
static unsigned waited;
static int producer_done(int fd, uint32_t blob) { (void)fd; waited += blob == BLOB; return 0; }

struct program {
    struct vkr_context *ctx;
    struct wire w;
    struct wire_ids ids;
    uint64_t pixels_at;      /* guest RAM of its packed copy */
    struct gpud_guest_map *pixels;
};

static bool run(struct program *p)
{
    const bool ok = vkr_context_submit_cmd(p->ctx, p->w.p, p->w.n);
    wire_reset(&p->w);
    return ok && !vkr_context_get_fatal(p->ctx);
}

static bool start(struct program *p, uint32_t id, uint64_t pixels_at)
{
    *p = (struct program){.ctx = vkr_context_create(id, retire, 5, "alias"), .pixels_at = pixels_at};
    if (!p->ctx) return false;
    wire_ids_init(&p->ids);
    wire_setup(&p->w, &p->ids);
    if (!run(p) || !vkr_context_get_object(p->ctx, p->ids.device)) return false;
    wire_objects(&p->w, &p->ids);
    p->ids.guest_buffer = IMAGE;       /* what the image queries ask about */
    assert(run(p));
    return true;
}

typedef void query_fn(struct wire *w, const struct wire_ids *ids, uint32_t res_id, size_t size);
static uint8_t reply[64 * 1024];
static void query(struct program *p, query_fn *encode)
{
    const struct gpud_guest_run run_ = {200 * MIB, sizeof(reply)};
    struct gpud_guest_map *map;
    assert(gpud_guest_map_create(&run_, 1, true, &map) == 0);
    assert(vkr_context_create_guest_resource(p->ctx, REPLY, run_.length, map));
    assert(gpud_guest_map_drop(map) == 0);
    encode(&p->w, &p->ids, REPLY, run_.length);
    assert(run(p));
    assert(pread(guest_fd, reply, sizeof(reply), (off_t)run_.addr) == (ssize_t)sizeof(reply));
    vkr_context_destroy_resource(p->ctx, REPLY);
}

static uint64_t pages(uint64_t bytes) { return (bytes + GPUD_GUEST_PAGE - 1) & ~(GPUD_GUEST_PAGE - 1); }

static void pixels_begin(struct program *p, uint64_t bytes)
{
    const struct gpud_guest_run at = {p->pixels_at, pages(bytes)};
    assert(gpud_guest_map_create(&at, 1, true, &p->pixels) == 0);
    assert(vkr_context_create_guest_resource(p->ctx, PIXELS, at.length, p->pixels));
    wire_pages_buffer(&p->w, &p->ids, BUFFER, BUFFER_MEMORY, PIXELS, at.length, 0);
    assert(run(p) && vkr_context_get_object(p->ctx, BUFFER));
}

static void program_end(struct program *p)
{
    wire_destroy_image(&p->w, &p->ids, IMAGE);
    wire_free_memory(&p->w, &p->ids, IMAGE_MEMORY);
    wire_destroy_buffer(&p->w, &p->ids, BUFFER);
    wire_free_memory(&p->w, &p->ids, BUFFER_MEMORY);
    assert(run(p));
    vkr_context_destroy_resource(p->ctx, PIXELS);
    vkr_context_destroy_resource(p->ctx, BLOB);
    assert(gpud_guest_map_drop(p->pixels) == 0);
}

struct shape { uint32_t vk, virgl; int red, blue; bool ten, opaque; };      /* red, blue: the bit each starts at */
static uint32_t colour(uint32_t x, uint32_t y, uint32_t frame)              /* 0xRRGGBB, no two pixels of a frame alike */
{
    return (x & 255) << 16 | (y & 255) << 8 | ((x >> 8 | (y >> 8) << 4) ^ frame * 0x5b);
}
static uint32_t stored(const struct shape *s, uint32_t c)
{
    const uint32_t r = c >> 16, g = c >> 8 & 255, b = c & 255;
    if (!s->ten) return r << s->red | g << 8 | b << s->blue | (s->opaque ? 0 : 0xffu << 24);
#define TEN(v) ((v) << 2 | (v) >> 6)
    return TEN(r) << s->red | TEN(g) << 10 | TEN(b) << s->blue | (s->opaque ? 0 : 3u << 30);
}

static void draw(struct program *p, const struct shape *s, uint32_t width, uint32_t height, uint32_t frame, uint32_t *scratch, bool first)
{
    for (uint32_t y = 0; y < height; y++)
        for (uint32_t x = 0; x < width; x++) scratch[y * width + x] = stored(s, colour(x, y, frame));
    const ssize_t bytes = (ssize_t)width * height * 4;
    assert(pwrite(guest_fd, scratch, (size_t)bytes, (off_t)p->pixels_at) == bytes);
    wire_copy_image(&p->w, &p->ids, IMAGE, BUFFER, width, height, 1, first);
    assert(run(p));
}

static void vulkan_reads(struct program *p, const struct shape *s, uint32_t width, uint32_t height, uint32_t frame, uint32_t *scratch)
{
    const ssize_t bytes = (ssize_t)width * height * 4;
    memset(scratch, 0xcc, (size_t)bytes);
    assert(pwrite(guest_fd, scratch, (size_t)bytes, (off_t)p->pixels_at) == bytes);
    wire_copy_image(&p->w, &p->ids, IMAGE, BUFFER, width, height, 0, 0);
    assert(run(p));
    assert(pread(guest_fd, scratch, (size_t)bytes, (off_t)p->pixels_at) == bytes);
    const uint32_t mask = !s->opaque ? UINT32_MAX : s->ten ? 0x3fffffffu : 0xffffffu;
    for (uint32_t y = 0; y < height; y++)
        for (uint32_t x = 0; x < width; x++) {
            const uint32_t want = stored(s, colour(x, y, frame)), got = scratch[y * width + x];
            if ((want ^ got) & mask) {
                printf("venus-alias-pages: Vulkan, frame %u, pixel %u,%u: %08x, want %08x\n", frame, x, y, got, want);
                abort();
            }
        }
}

static void shader(uint32_t handle, uint32_t kind, const char *text)
{
    uint32_t body[5 + 128] = {handle, kind, (uint32_t)strlen(text) + 1, 300, 0};
    assert(strlen(text) < 512);
    memcpy(body + 5, text, strlen(text));
    gl_cmd(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SHADER, body, 5 + ((uint32_t)strlen(text) + 4) / 4);
}

/* what a compositor needs to draw a window */
static void gl_setup(uint32_t width, uint32_t height)
{
    gl_resource(TARGET, 2, VIRGL_FORMAT_B8G8R8A8_UNORM, VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW, width, height);
    gl_resource(VERTICES, 0, VIRGL_FORMAT_R8_UNORM, VIRGL_BIND_VERTEX_BUFFER, 128, 1);
    uint32_t quad[11 + 32] = {VERTICES, 0, 0, 0, 0, 0, 0, 0, 128, 1, 1};
    for (unsigned i = 0; i < 4; i++) {
        const float u = (float)(i & 1), v = (float)(i >> 1), vertex[8] = {u * 2 - 1, v * 2 - 1, 0, 1, u, v, 0, 1};
        memcpy(quad + 11 + i * 8, vertex, sizeof(vertex));
    }
    GL_CMD(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SURFACE, SURFACE, TARGET, VIRGL_FORMAT_B8G8R8A8_UNORM, 0, 0);
    GL_CMD(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_BLEND, BLEND, 0, 0, 0xfu << 27, 0, 0, 0, 0, 0, 0, 0);
    GL_CMD(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_DSA, DSA, 0, 0, 0, 0);
    GL_CMD(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_RASTERIZER, RASTER, 1u << 1 | 1u << 29, f32(1), 0, 0, f32(1), 0, 0, 0);
    GL_CMD(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_VERTEX_ELEMENTS, ELEMENTS, 0, 0, 0, VIRGL_FORMAT_R32G32B32A32_FLOAT, 16, 0, 0, VIRGL_FORMAT_R32G32B32A32_FLOAT);
    GL_CMD(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SAMPLER_STATE, SAMPLER, 2u | 2u << 3 | 2u << 6 | 2u << 11, 0, 0, 0, 0, 0, 0, 0);
    shader(VS, 0, "VERT\nDCL IN[0]\nDCL IN[1]\nDCL OUT[0], POSITION\nDCL OUT[1], GENERIC[0]\n  0: MOV OUT[0], IN[0]\n  1: MOV OUT[1], IN[1]\n  2: END\n");
    shader(FS, 1, "FRAG\nPROPERTY FS_COLOR0_WRITES_ALL_CBUFS 1\nDCL IN[0], GENERIC[0], LINEAR\nDCL OUT[0], COLOR\nDCL SAMP[0]\nDCL SVIEW[0], 2D, FLOAT\n"
                  "  0: TEX OUT[0], IN[0], SAMP[0], 2D\n  1: END\n");
    GL_CMD(VIRGL_CCMD_BIND_OBJECT, VIRGL_OBJECT_BLEND, BLEND);
    GL_CMD(VIRGL_CCMD_BIND_OBJECT, VIRGL_OBJECT_DSA, DSA);
    GL_CMD(VIRGL_CCMD_BIND_OBJECT, VIRGL_OBJECT_RASTERIZER, RASTER);
    GL_CMD(VIRGL_CCMD_BIND_OBJECT, VIRGL_OBJECT_VERTEX_ELEMENTS, ELEMENTS);
    GL_CMD(VIRGL_CCMD_BIND_SHADER, 0, VS, 0);
    GL_CMD(VIRGL_CCMD_BIND_SHADER, 0, FS, 1);
    GL_CMD(VIRGL_CCMD_BIND_SAMPLER_STATES, 0, 1, 0, SAMPLER);
    gl_cmd(VIRGL_CCMD_RESOURCE_INLINE_WRITE, 0, quad, sizeof(quad) / 4);
    GL_CMD(VIRGL_CCMD_SET_VERTEX_BUFFERS, 0, 32, 0, VERTICES);
    GL_CMD(VIRGL_CCMD_SET_FRAMEBUFFER_STATE, 0, 1, 0, SURFACE);
    GL_CMD(VIRGL_CCMD_SET_VIEWPORT_STATE, 0, 0, f32((float)width / 2), f32((float)height / 2), f32(0.5f), f32((float)width / 2), f32((float)height / 2), f32(0.5f));
    gl_run();
}

static void gl_reads(const struct shape *s, uint32_t width, uint32_t height, uint32_t frame, uint32_t *scratch)
{
    const unsigned before = waited;
    GL_CMD(VIRGL_CCMD_CLEAR, 0, 4, f32(0.5f), f32(0.5f), f32(0.5f), f32(0.5f), 0, 0, 0);
    GL_CMD(VIRGL_CCMD_SET_SAMPLER_VIEWS, 0, 1, 0, SAMPLER_VIEW);
    GL_CMD(VIRGL_CCMD_DRAW_VBO, 0, 0, 4, 5, 0, 1, 0, 0, 0, 0, 0, 3, 0);
    gl_run();
    assert(waited > before);         /* each draw first waits for the program that made the image */
    gl_transfer(TARGET, width, height, scratch, false);
    for (uint32_t y = 0; y < height; y++)
        for (uint32_t x = 0; x < width; x++) {
            const uint32_t want = colour(x, y, frame) | 0xffu << 24, got = scratch[y * width + x];
            for (unsigned shift = 0; shift < 32; shift += 8)
                if (abs((int)(want >> shift & 255) - (int)(got >> shift & 255)) > (s->ten ? 1 : 0)) {
                    printf("venus-alias-pages: OpenGL, frame %u, pixel %u,%u: %08x, want %08x\n", frame, x, y, got, want);
                    abort();
                }
        }
}

static void hold(void *cookie) { gpud_guest_map_hold(cookie); }
static void release(void *cookie) { gpud_guest_map_drop(cookie); }

static void image(struct program *a, struct program *b, const struct shape *s, uint32_t width, uint32_t height)
{
    static const struct virgl_guest_pages_ops ops = {.hold = hold, .release = release};
    uint32_t *const scratch = malloc((size_t)width * height * 4);
    assert(scratch);
    /* the program that draws */
    wire_shared_image(&a->w, &a->ids, IMAGE, s->vk, width, height, 0);
    assert(run(a) && vkr_context_get_object(a->ctx, IMAGE));
    query(a, wire_image_size_query);
    const uint64_t size = wire_image_size_reply(reply, sizeof(reply));
    uint64_t offset, bytes;
    query(a, wire_image_layout_query);
    const uint64_t pitch = wire_image_layout_reply(reply, sizeof(reply), &offset, &bytes);
    assert(pitch >= width * 4 && offset == 0 && size >= pitch * height);
    /* its pages, in two pieces of guest RAM */
    const uint64_t length = pages(size), head = pages(length / 2);
    const struct gpud_guest_run runs[2] = {{64 * MIB, head}, {16 * MIB, length - head}};
    struct gpud_guest_map *map, *view;
    assert(gpud_guest_map_create(runs, length > head ? 2 : 1, true, &map) == 0 && gpud_guest_map_child(map, &view) == 0);
    gpud_guest_map_observe(map);
    assert(vkr_context_create_guest_resource(a->ctx, BLOB, length, map));
    wire_window_memory(&a->w, &a->ids, IMAGE, IMAGE_MEMORY, BLOB, size, WIRE_TYPE_LOCAL);
    assert(run(a) && vkr_context_get_object(a->ctx, IMAGE_MEMORY));
    pixels_begin(a, (uint64_t)width * height * 4);
    /* the program that was given it */
    wire_shared_image(&b->w, &b->ids, IMAGE, s->vk, width, height, pitch);
    assert(run(b) && vkr_context_get_object(b->ctx, IMAGE));
    assert(vkr_context_create_guest_resource(b->ctx, BLOB, length, map));
    wire_window_memory(&b->w, &b->ids, IMAGE, IMAGE_MEMORY, BLOB, size, WIRE_TYPE_LOCAL);
    assert(run(b) && vkr_context_get_object(b->ctx, IMAGE_MEMORY));
    pixels_begin(b, (uint64_t)width * height * 4);

    draw(a, s, width, height, 1, scratch, true);
    /* KWin */
    assert(virgl_renderer_context_create(GL_CTX, 5, "alias") == 0);
    gl_setup(width, height);
    assert(virgl_renderer_resource_import_guest_pages(BLOB, gpud_guest_map_va(view), length, &ops, view) == 0);
    virgl_renderer_ctx_attach_resource(GL_CTX, (int)BLOB);
    GL_CMD(VIRGL_CCMD_PIPE_RESOURCE_SET_TYPE, 0, BLOB, s->virgl, VIRGL_BIND_SAMPLER_VIEW, width, height, 0, 0, 0, (uint32_t)pitch, 0);
    GL_CMD(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SAMPLER_VIEW, SAMPLER_VIEW, BLOB, s->virgl | 2u << 24, 0, 0, 0u | 1u << 3 | 2u << 6 | 3u << 9);
    gl_run();
    for (uint32_t frame = 1; frame <= 3; frame++) {
        if (frame > 1) draw(a, s, width, height, frame, scratch, false);
        gl_reads(s, width, height, frame, scratch);
        vulkan_reads(b, s, width, height, frame, scratch);
    }
    draw(b, s, width, height, 4, scratch, false);
    gl_reads(s, width, height, 4, scratch);
    vulkan_reads(a, s, width, height, 4, scratch);

    /* the programs go first; OpenGL still reads the last frame, and its end gives the pages back */
    program_end(a);
    program_end(b);
    gl_reads(s, width, height, 4, scratch);
    assert(gpud_guest_map_drop(map) == 0 && gpud_guest_map_state(map) == GPUD_GUEST_MAPPED);
    gl_drop(BLOB);
    gl_drop(TARGET);
    gl_drop(VERTICES);
    virgl_renderer_context_destroy(GL_CTX);
    assert(gpud_guest_map_drop(view) == 0 && gpud_guest_map_state(map) == GPUD_GUEST_UNMAPPED);
    gpud_guest_map_unobserve(map);
    free(scratch);
    printf("ok   VkFormat %u, %ux%u\n", s->vk, width, height);
    fflush(stdout);
}

int main(void)
{
    if (!guest_pages_gl_start()) {
        puts("venus-alias-pages: SKIP (no OpenGL)");
        return 77;
    }
    vrend_renderer_set_venus_wait(producer_done);
    struct program a, b;
    if (!start(&a, 300, 128 * MIB) || !start(&b, 301, 160 * MIB)) {
        puts("venus-alias-pages: SKIP (no Vulkan)");
        return 77;
    }
    struct wire_heap before[16], after[16];
    query(&a, wire_memory_query);
    assert(wire_memory_reply(reply, sizeof(reply), before) == 2);
    driver_bytes = 200 * MIB;
    query(&a, wire_memory_query);
    assert(wire_memory_reply(reply, sizeof(reply), after) == 2);
    assert(after[0].usage == before[0].usage + 200 * MIB && after[1].usage == before[1].usage);
    assert(after[0].budget <= before[0].budget && after[1].budget <= before[1].budget);
    assert(after[0].budget - after[0].usage + after[1].usage + after[0].usage <= after[0].size + after[1].size);
    query(&b, wire_memory_query);
    assert(wire_memory_reply(reply, sizeof(reply), after) == 2 && after[0].usage == before[0].usage);    /* another program's */
    driver_bytes = 0;

    static const struct shape shapes[] = {
        {VK_FORMAT_B8G8R8A8_UNORM, VIRGL_FORMAT_B8G8R8A8_UNORM, 16, 0, false, false},
        {VK_FORMAT_B8G8R8A8_UNORM, VIRGL_FORMAT_B8G8R8X8_UNORM, 16, 0, false, true},
        {VK_FORMAT_R8G8B8A8_UNORM, VIRGL_FORMAT_R8G8B8A8_UNORM, 0, 16, false, false},
        {VK_FORMAT_R8G8B8A8_UNORM, VIRGL_FORMAT_R8G8B8X8_UNORM, 0, 16, false, true},
        {VK_FORMAT_A2R10G10B10_UNORM_PACK32, VIRGL_FORMAT_B10G10R10A2_UNORM, 20, 0, true, false},
        {VK_FORMAT_A2B10G10R10_UNORM_PACK32, VIRGL_FORMAT_R10G10B10A2_UNORM, 0, 20, true, false},
        {VK_FORMAT_A2B10G10R10_UNORM_PACK32, VIRGL_FORMAT_R10G10B10X2_UNORM, 0, 20, true, true},
    };
    static const uint32_t sizes[][2] = {{1920, 1080}, {641, 483}, {300, 200}};
    for (unsigned i = 0; i < sizeof(shapes) / sizeof(shapes[0]); i++)
        for (unsigned j = 0; j < 3; j++) image(&a, &b, &shapes[i], sizes[j][0], sizes[j][1]);
    vkr_context_destroy(a.ctx);
    vkr_context_destroy(b.ctx);
    wire_free(&a.w);
    wire_free(&b.w);
    virgl_renderer_cleanup(NULL);
    puts("venus-alias-pages: PASS");
    return 0;
}
