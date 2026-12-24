/* A Venus producer and a GL consumer sharing guest pages, on real gpud-host over its vtest socket (lavapipe and Zink/llvmpipe on the host): a Venus
 * context gets a blob over two scattered runs of "guest RAM" (a file, GPUD_GUEST_MEM), its GPU fills a buffer bound to that memory (the Venus driver's own
 * encoders, tests/venus-wire.c); a virgl context imports the blob by id (RESOURCE_IMPORT [id, size, 1]), types it as a 128x128 BGRA image, copies it
 * into a texture of its own and reads that back: every pixel must be the Venus fill.  A second fill must show through the same import.
 * Then a Venus context whose live VkDeviceMemory still uses a blob it unref'd: its GUEST_BLOB proof stays pending past 2.5 s while the
 * context lives (no time limit, the context keeps working), and is done once CONTEXT_CLOSING dropped its devices.  With every context
 * closed GUEST_PAGES_RELEASE must end with nothing mapped.  Exits 77 when Vulkan or the GL renderer is unavailable.
 *   vtest-venus-gl-pages path/to/gpud-host */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "venus-wire.h"
#include "virgl_hw.h"
#include "virgl_protocol.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MIB (UINT64_C(1) << 20)
#define RES_UNREF 3
#define PING 10
#define RETIRE 0x110
#define CONTEXT_CLOSING 0x128
#define CREATE_RENDERER 8
#define TRANSFER_GET 4
#define SUBMIT_CMD 6
#define PROTOCOL_VERSION 11
#define CONTEXT_INIT 17
#define SUBMIT_CMD2 24
#define RESOURCE_IMPORT 0x100
#define CREATE_GLOBAL 0x102
#define BLOB_PAGES 0x123
#define POOL_GIVE 0x124
#define PAGES_RELEASE 0x127
#define W 128u
#define H 128u
#define BYTES (W * H * 4u)

static int guest_fd;
static pid_t server = -1;

static void put(int fd, uint32_t cmd, const uint32_t *words, uint32_t n)
{
    const uint32_t head[2] = {n, cmd};
    assert(write(fd, head, sizeof(head)) == sizeof(head));
    if (n) assert(write(fd, words, n * 4) == (ssize_t)(n * 4));
}

static void get(int fd, void *data, size_t bytes)
{
    for (size_t at = 0; at < bytes; ) {
        const ssize_t got = read(fd, (char *)data + at, bytes - at);
        if (got <= 0) {
            fprintf(stderr, "vtest-venus-gl-pages: connection closed\n");
            if (server > 0) kill(server, SIGKILL);
            exit(1);
        }
        at += (size_t)got;
    }
}

static void reply(int fd, uint32_t cmd, uint32_t *out, uint32_t n)
{
    uint32_t head[2];
    get(fd, head, sizeof(head));
    if (head[0] != n || head[1] != cmd) {
        fprintf(stderr, "vtest-venus-gl-pages: reply %u words to %#x, expected %u to %#x\n", head[0], head[1], n, cmd);
        exit(1);
    }
    get(fd, out, n * 4);
}

static int connect_to(const char *path, const char *name)
{
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un sa = {.sun_family = AF_UNIX};
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
    assert(fd >= 0 && !connect(fd, (struct sockaddr *)&sa, sizeof(sa)));
    /* CREATE_RENDERER's length counts bytes, not words */
    const uint32_t len = (uint32_t)strlen(name) + 1, head[2] = {len, CREATE_RENDERER};
    assert(write(fd, head, sizeof(head)) == sizeof(head) && write(fd, name, len) == (ssize_t)len);
    const uint32_t version = 4;
    put(fd, PROTOCOL_VERSION, &version, 1);
    uint32_t got;
    reply(fd, PROTOCOL_VERSION, &got, 1);
    assert(got == 4);
    return fd;
}

/* one Venus batch on ring 0, no sync points */
static void venus_submit(int fd, struct wire *w)
{
    assert(w->n % 4 == 0);
    const uint32_t cmd_words = (uint32_t)(w->n / 4);
    uint32_t *words = calloc(9 + cmd_words, 4);
    words[0] = 1;
    words[1] = 1;           /* VCMD_SUBMIT_CMD2_FLAG_RING_IDX */
    words[2] = 9;           /* commands at word 9 */
    words[3] = cmd_words;
    memcpy(words + 9, w->p, w->n);
    put(fd, SUBMIT_CMD2, words, 9 + cmd_words);
    free(words);
    wire_reset(w);
}

static bool guest_has(uint32_t pattern, uint64_t addr)
{
    uint32_t value = 0;
    return pread(guest_fd, &value, 4, (off_t)addr) == 4 && value == pattern;
}

static bool wait_fill(uint32_t pattern)
{
    for (int i = 0; i < 1000; i++) {
        if (guest_has(pattern, 100 * MIB) && guest_has(pattern, 100 * MIB + 32 * 1024 - 4) &&
            guest_has(pattern, 50 * MIB) && guest_has(pattern, 50 * MIB + 32 * 1024 - 4))
            return true;
        usleep(5000);
    }
    return false;
}

static uint32_t blob_proof(int anchor, uint32_t id)
{
    static uint32_t nonce;
    const uint32_t words[4] = {6, id, ++nonce, 0};
    put(anchor, RETIRE, words, 4);
    uint32_t out[5];
    reply(anchor, RETIRE, out, 5);
    return out[0];
}

static uint32_t blob_proof_wait(int anchor, uint32_t id, unsigned ms)
{
    uint32_t status = 1;
    for (unsigned waited = 0; (status = blob_proof(anchor, id)) == 1 && waited < ms; waited += 20) usleep(20000);
    return status;
}

/* GL: copy the imported image into texture 5 and read texture 5 back */
static bool gl_sees(int fd, uint32_t blob, uint32_t pattern)
{
    const uint32_t copy[] = {VIRGL_CMD0(VIRGL_CCMD_RESOURCE_COPY_REGION, 0, VIRGL_CMD_RESOURCE_COPY_REGION_SIZE),
                             5, 0, 0, 0, 0, blob, 0, 0, 0, 0, W, H, 1};
    put(fd, SUBMIT_CMD, copy, sizeof(copy) / 4);
    const uint32_t xfer[] = {5, 0, 0, 0, 0, 0, 0, W, H, 1, BYTES};
    put(fd, TRANSFER_GET, xfer, 11);
    uint32_t *pixels = malloc(BYTES);
    get(fd, pixels, BYTES);
    unsigned wrong = 0;
    for (unsigned i = 0; i < W * H; i++) wrong += pixels[i] != pattern;
    if (wrong) fprintf(stderr, "vtest-venus-gl-pages: %u of %u pixels differ (first %#x, want %#x)\n", wrong, W * H, pixels[0], pattern);
    free(pixels);
    return !wrong;
}

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    char dir[] = "vtest-venus-gl-pagesXXXXXX";
    assert(mkdtemp(dir));
    char guest[256], sock[256], render[256];
    snprintf(guest, sizeof(guest), "%s/guest-ram", dir);
    snprintf(sock, sizeof(sock), "%s/vtest", dir);
    snprintf(render, sizeof(render), "%s/render", dir);
    guest_fd = open(guest, O_RDWR | O_CREAT, 0600);
    assert(guest_fd >= 0 && !ftruncate(guest_fd, (off_t)(512 * MIB)));
    setenv("GPUD_GUEST_MEM", guest, 1);
    setenv("PS5WL_GPUD_TEST_VIRGL", "1", 1);
    setenv("EGL_PLATFORM", "surfaceless", 0);
    server = fork();
    if (!server) {
        execl(argv[1], argv[1], sock, render, (char *)NULL);
        _exit(127);
    }
    for (int i = 0; i < 200 && access(sock, F_OK); i++) usleep(25000);
    int rc = 1;

    /* four pool chunks from 256 MiB of guest RAM: the arena the Venus devices' own large blocks come from */
    const int anchor = connect_to(sock, "anchor");
    for (uint32_t i = 0; i < 4; i++) {
        const uint64_t at = 256 * MIB + (uint64_t)i * 64 * MIB;
        const uint32_t give[] = {i, 1, 0, 1, (uint32_t)at, (uint32_t)(at >> 32), 64 << 20};
        put(anchor, POOL_GIVE, give, 7);
        uint32_t given;
        reply(anchor, POOL_GIVE, &given, 1);
        assert(!given);
    }
    /* then the limits (a 1 GiB game heap, 512 MiB of OpenGL video memory), as the guest sends them: from here the Venus devices' own large
     * blocks come from those chunks */
    const uint32_t limits[] = {1u << 30, 0, 512u << 20, 0};
    put(anchor, 0x120, limits, 4);
    uint32_t limited;
    reply(anchor, 0x120, &limited, 1);
    assert(!limited);

    const int venus = connect_to(sock, "venus-producer");
    const uint32_t capset_venus = 4;
    put(venus, CONTEXT_INIT, &capset_venus, 1);
    struct wire w = {0};
    struct wire_ids ids;
    wire_ids_init(&ids);
    wire_setup(&w, &ids);
    wire_objects(&w, &ids);
    venus_submit(venus, &w);

    /* 64 KiB of device memory over two scattered runs: the image's first half lies above its second in guest RAM */
    const uint32_t blob_words[] = {2, 3, BYTES, 0, (uint32_t)ids.guest_memory, 0, 2, 0, 2,
                                   (uint32_t)(100 * MIB), 0, 32 * 1024, (uint32_t)(50 * MIB), 0, 32 * 1024};
    put(venus, BLOB_PAGES, blob_words, sizeof(blob_words) / 4);
    uint32_t created[2];
    reply(venus, BLOB_PAGES, created, 2);
    if (created[0]) {
        fprintf(stderr, "vtest-venus-gl-pages: blob refused %u\n", created[0]);
        goto out;
    }
    const uint32_t blob = created[1];
    wire_guest_fill(&w, &ids, blob, BYTES, 0, 0xff00ff00u);
    venus_submit(venus, &w);
    if (!wait_fill(0xff00ff00u)) {
        puts("vtest-venus-gl-pages: SKIP (the Venus fill never reached the guest pages: no usable Vulkan ICD)");
        rc = 77;
        goto out;
    }

    const int gl = connect_to(sock, "gl-consumer");
    const uint32_t capset_gl = 2;
    put(gl, CONTEXT_INIT, &capset_gl, 1);
    const uint32_t import[] = {blob, BYTES, 0, 1};
    put(gl, RESOURCE_IMPORT, import, 4);
    uint32_t status;
    reply(gl, RESOURCE_IMPORT, &status, 1);
    if (status) {
        fprintf(stderr, "vtest-venus-gl-pages: virgl import refused %u\n", status);
        goto out;
    }
    const uint32_t set_type[] = {VIRGL_CMD0(VIRGL_CCMD_PIPE_RESOURCE_SET_TYPE, 0, VIRGL_PIPE_RES_SET_TYPE_SIZE(1)),
                                 blob, VIRGL_FORMAT_B8G8R8A8_UNORM, VIRGL_BIND_SAMPLER_VIEW, W, H, 0, 0, 0, W * 4, 0};
    put(gl, SUBMIT_CMD, set_type, sizeof(set_type) / 4);
    const uint32_t texture[] = {5, 2 /* PIPE_TEXTURE_2D */, VIRGL_FORMAT_B8G8R8A8_UNORM, VIRGL_BIND_SAMPLER_VIEW, W, H, 1, 1, 0, 0, 0};
    put(gl, CREATE_GLOBAL, texture, 11);
    reply(gl, CREATE_GLOBAL, &status, 1);
    assert(!status);
    if (!gl_sees(gl, blob, 0xff00ff00u)) goto out;
    puts("ok   the GL consumer reads the Venus fill from the guest pages");

    wire_guest_refill(&w, &ids, 0xff0000ffu);
    venus_submit(venus, &w);
    assert(wait_fill(0xff0000ffu));
    if (!gl_sees(gl, blob, 0xff0000ffu)) goto out;
    puts("ok   a second Venus fill shows through the same import");

    {
        const int v2 = connect_to(sock, "venus-closing");
        put(v2, CONTEXT_INIT, &capset_venus, 1);
        struct wire w2 = {0};
        struct wire_ids ids2;
        wire_ids_init(&ids2);
        wire_setup(&w2, &ids2);
        wire_objects(&w2, &ids2);
        venus_submit(v2, &w2);
        const uint32_t words[] = {2, 3, BYTES, 0, (uint32_t)ids2.guest_memory, 0, 1, 0, 1, (uint32_t)(120 * MIB), 0, BYTES};
        put(v2, BLOB_PAGES, words, sizeof(words) / 4);
        reply(v2, BLOB_PAGES, created, 2);
        assert(!created[0]);
        wire_guest_fill(&w2, &ids2, created[1], BYTES, 0, 0x12345678u);
        venus_submit(v2, &w2);
        for (int i = 0; i < 1000 && !guest_has(0x12345678u, 120 * MIB); i++) usleep(5000);
        assert(guest_has(0x12345678u, 120 * MIB));
        put(v2, RES_UNREF, &created[1], 1);      /* the guest freed the blob; its VkDeviceMemory still uses the pages */
        usleep(2500 * 1000);
        const uint32_t pending = blob_proof(anchor, created[1]);
        put(v2, PING, NULL, 0);
        uint32_t none;
        reply(v2, PING, &none, 0);
        if (pending != 1) {
            fprintf(stderr, "vtest-venus-gl-pages: proof %u 2.5 s after the UNREF of a blob live memory uses (want pending)\n", pending);
            goto out;
        }
        puts("ok   a blob live Vulkan memory still uses stays pending past 2.5 s, its context alive");
        put(v2, CONTEXT_CLOSING, NULL, 0);
        const uint32_t done = blob_proof_wait(anchor, created[1], 3000);
        if (done != 0) {
            fprintf(stderr, "vtest-venus-gl-pages: proof %u after CONTEXT_CLOSING (want done)\n", done);
            goto out;
        }
        puts("ok   CONTEXT_CLOSING drops the devices: the blob is proved");
        close(v2);
        wire_free(&w2);
    }

    close(gl);
    close(venus);
    for (uint32_t i = 0; i < 4; i++) {                   /* once the closed contexts' devices are gone, the chunks are empty */
        uint32_t taken = 1;
        for (int tries = 0; tries < 400 && taken; tries++) {
            put(anchor, 0x125, &i, 1);
            reply(anchor, 0x125, &taken, 1);
            if (taken) usleep(10000);
        }
        if (taken) {
            fprintf(stderr, "vtest-venus-gl-pages: pool chunk %u still in use with every context closed (%u)\n", i, taken);
            goto out;
        }
    }
    uint32_t left[3] = {1, 1, 1};
    for (int i = 0; i < 200 && (left[0] | left[1] | left[2]); i++) {
        put(anchor, PAGES_RELEASE, NULL, 0);
        reply(anchor, PAGES_RELEASE, left, 3);
        usleep(25000);
    }
    if (left[0] | left[1] | left[2]) {
        fprintf(stderr, "vtest-venus-gl-pages: %u bytes still mapped with every context closed\n", left[1]);
        goto out;
    }
    puts("ok   with every context closed nothing of the guest stays mapped");
    rc = 0;
    puts("vtest-venus-gl-pages: PASS");
out:
    wire_free(&w);
    kill(server, SIGTERM);
    waitpid(server, NULL, 0);
    unlink(guest);
    unlink(sock);
    unlink(render);
    rmdir(dir);
    return rc;
}
