/* Host test of the compositor's half of the zero-copy scanout: the live-image table (src/gpu_image.c), the RAM window (src/ram_window.c, the Linux host branch) and the descriptor the host builds and the
 * compositor checks (src/backend/ps5/zc_desc.h).  Driven by compositor/tests/gpu-image-host.py, which also builds four defective copies that this program must fail on. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "gpu_image.h"
#include "ram_window.h"
#include "backend/ps5/zc_desc.h"

static int checks, failures;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static int freed;
static void free_cb(void *priv) { freed++; *(int *)priv = 1; }

static void test_image_table(void)
{
    uint32_t d[PS5WL_GPU_IMAGE_WORDS], other[PS5WL_GPU_IMAGE_WORDS];
    int gone = 0;
    uint64_t h, h2;
    void *t1, *t2;

    ps5_zc_desc_fill(d, (void *)(uintptr_t)0x40000000, 0x10000, 64, 64, 256, VK_FORMAT_B8G8R8A8_UNORM, PS5_ZC_IMAGE_DUMB_WINDOW);
    memcpy(other, d, sizeof(d));
    other[0] += 0x4000;                                           /* a window the host never made */
    h = ps5wl_gpu_image_add(d, free_cb, &gone);
    CHECK(h != 0 && ps5wl_gpu_image_live() == 1);
    CHECK(ps5wl_gpu_image_acquire(h + 1, d, PS5WL_GPU_IMAGE_WORDS) == NULL);          /* unknown handle */
    CHECK(ps5wl_gpu_image_acquire(h, other, PS5WL_GPU_IMAGE_WORDS) == NULL);          /* the right handle naming another address: refused, never sampled */
    CHECK(ps5wl_gpu_image_acquire(h, d, PS5WL_GPU_IMAGE_WORDS - 1) == NULL);
    t1 = ps5wl_gpu_image_acquire(h, d, PS5WL_GPU_IMAGE_WORDS);
    t2 = ps5wl_gpu_image_acquire(h, d, PS5WL_GPU_IMAGE_WORDS);
    CHECK(t1 != NULL && t2 != NULL);
    CHECK(ps5wl_gpu_image_release(h) == 0);                       /* the core lets go while the compositor still reads */
    CHECK(gone == 0 && freed == 0);                               /* the window stays mapped */
    CHECK(ps5wl_gpu_image_release(h) == -1);                      /* never a double release */
    CHECK(ps5wl_gpu_image_acquire(h, d, PS5WL_GPU_IMAGE_WORDS) == NULL);   /* a released image cannot be claimed any more */
    CHECK(ps5wl_gpu_image_wait_idle(20) == 1);                    /* held: HALT must not give the memory back */
    ps5wl_gpu_image_put(t1);
    CHECK(gone == 0);
    ps5wl_gpu_image_put(t2);
    CHECK(gone == 1 && freed == 1 && ps5wl_gpu_image_live() == 0);          /* the last claim unmaps, once */
    CHECK(ps5wl_gpu_image_wait_idle(20) == 0);
    h2 = ps5wl_gpu_image_add(d, free_cb, &gone);
    CHECK(h2 != h && h2 != 0);                                    /* handles are never reused */
    gone = 0;
    CHECK(ps5wl_gpu_image_release(h2) == 0 && gone == 1);         /* no compositor claim: gone at the core's release */
}

static void test_ram_window(void)
{
    char *mem = mmap(NULL, 0x20000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    char *a = (char *)(((uintptr_t)mem + 0x3fff) & ~(uintptr_t)0x3fff);
    struct lkl_gpu_run r[2];
    void *win = NULL, *tok = (void *)1;
    size_t bytes = 0;

    CHECK(mem != MAP_FAILED);
    memset(a, 0x5a, 0x4000);
    r[0] = (struct lkl_gpu_run){ a, 0, 0x4000 };
    CHECK(ps5wl_ram_window_map(r, 1, &win, &bytes, &tok) == 0);
    CHECK(win == (void *)a && bytes == 0x4000 && tok == NULL);   /* the guest's own pages are the window: no copy */
    a[100] = 0x11;
    CHECK(((char *)win)[100] == 0x11);
    ps5wl_ram_window_unmap(tok);
    r[0] = (struct lkl_gpu_run){ a, 0, 0x2000 };                  /* a partial last group still maps whole groups */
    CHECK(ps5wl_ram_window_map(r, 1, &win, &bytes, &tok) == 0 && bytes == 0x4000);
    r[1] = (struct lkl_gpu_run){ a + 0x4000, 0x4000, 0x4000 };
    CHECK(ps5wl_ram_window_map(r, 2, &win, &bytes, &tok) == -ENOTSUP);       /* stitching needs a remap: refused, never a copy */
    r[0] = (struct lkl_gpu_run){ a + 0x1000, 0x1000, 0x4000 };
    CHECK(ps5wl_ram_window_map(r, 1, &win, &bytes, &tok) == -EINVAL);        /* not a 16 KiB group */
    CHECK(ps5wl_ram_window_map(r, 0, &win, &bytes, &tok) == -EINVAL);
    munmap(mem, 0x20000);
}

static void test_desc(void)
{
    uint32_t d[PS5_ZC_DESC_WORDS];
    void *win = (void *)(uintptr_t)0x40000000;

    ps5_zc_desc_fill(d, win, 0x10000, 64, 64, 256, VK_FORMAT_R8G8B8A8_UNORM, PS5_ZC_IMAGE_DUMB_WINDOW);
    CHECK(ps5_zc_desc_check(d, 64, 64) == 0);
    CHECK(ps5_zc_desc_check(d, 64, 63) == 2 && ps5_zc_desc_check(d, 32, 64) == 2);                     /* the scanout size is the descriptor's */
    d[PS5_ZC_IMAGE_FLAGS] |= PS5_ZC_IMAGE_Y_FLIP;
    CHECK(ps5_zc_desc_check(d, 64, 64) == 0);                                                           /* a bottom-up resource is fine: the compositor flips */
    ps5_zc_desc_fill(d, win, 0x10000, 64, 64, 256, VK_FORMAT_B8G8R8A8_UNORM, PS5_ZC_IMAGE_NATIVE);
    CHECK(ps5_zc_desc_check(d, 64, 64) == 0);                                                           /* the driver's own layout */
    {   /* every corruption is refused */
        uint32_t c[PS5_ZC_DESC_WORDS];

        ps5_zc_desc_fill(c, (void *)(uintptr_t)0x40000100, 0x10000, 64, 64, 256, VK_FORMAT_B8G8R8A8_UNORM, PS5_ZC_IMAGE_DUMB_WINDOW);
        CHECK(ps5_zc_desc_check(c, 64, 64) == 1);                                                       /* a window address off the 16 KiB group */
        ps5_zc_desc_fill(c, win, 0x10100, 64, 64, 256, VK_FORMAT_B8G8R8A8_UNORM, PS5_ZC_IMAGE_DUMB_WINDOW);
        CHECK(ps5_zc_desc_check(c, 64, 64) == 1);
        ps5_zc_desc_fill(c, NULL, 0x10000, 64, 64, 256, VK_FORMAT_B8G8R8A8_UNORM, PS5_ZC_IMAGE_DUMB_WINDOW);
        CHECK(ps5_zc_desc_check(c, 64, 64) == 1);
        ps5_zc_desc_fill(c, win, 0x10000, 64, 64, 256, VK_FORMAT_R8G8B8A8_SRGB, PS5_ZC_IMAGE_DUMB_WINDOW);
        CHECK(ps5_zc_desc_check(c, 64, 64) == 5);
        ps5_zc_desc_fill(c, win, 0x10000, 64, 64, 255, VK_FORMAT_B8G8R8A8_UNORM, PS5_ZC_IMAGE_DUMB_WINDOW);
        CHECK(ps5_zc_desc_check(c, 64, 64) == 13);                                                      /* row pitch not a multiple of 4 */
        ps5_zc_desc_fill(c, win, 0x10000, 64, 64, 128, VK_FORMAT_B8G8R8A8_UNORM, PS5_ZC_IMAGE_DUMB_WINDOW);
        CHECK(ps5_zc_desc_check(c, 64, 64) == 13);                                                      /* shorter than a row */
        ps5_zc_desc_fill(c, win, 0x4000, 64, 64, 4096, VK_FORMAT_B8G8R8A8_UNORM, PS5_ZC_IMAGE_DUMB_WINDOW);
        CHECK(ps5_zc_desc_check(c, 64, 64) == 14);                                                      /* the image runs past the window */
        ps5_zc_desc_fill(c, win, 0x10000, 64, 64, 256, VK_FORMAT_B8G8R8A8_UNORM, PS5_ZC_IMAGE_DUMB_WINDOW | PS5_ZC_IMAGE_NATIVE);
        CHECK(ps5_zc_desc_check(c, 64, 64) == 11);                                                      /* both layouts at once */
        ps5_zc_desc_fill(c, win, 0x10000, 64, 64, 256, VK_FORMAT_B8G8R8A8_UNORM, PS5_ZC_IMAGE_Y_FLIP);
        CHECK(ps5_zc_desc_check(c, 64, 64) == 11);                                                      /* neither */
        ps5_zc_desc_fill(c, win, 0x10000, 64, 64, 256, VK_FORMAT_B8G8R8A8_UNORM, PS5_ZC_IMAGE_DUMB_WINDOW | 8u);
        CHECK(ps5_zc_desc_check(c, 64, 64) == 11);                                                      /* an unknown flag */
        ps5_zc_desc_fill(c, win, 0x10000, 64, 64, 256, VK_FORMAT_B8G8R8A8_UNORM, PS5_ZC_IMAGE_DUMB_WINDOW);
        c[PS5_ZC_PLANE0_OFFSET] = 4;
        CHECK(ps5_zc_desc_check(c, 64, 64) == 9);
        ps5_zc_desc_fill(c, win, 0x10000, 64, 64, 256, VK_FORMAT_B8G8R8A8_UNORM, PS5_ZC_IMAGE_DUMB_WINDOW);
        c[PS5_ZC_TILING] = VK_IMAGE_TILING_OPTIMAL;
        CHECK(ps5_zc_desc_check(c, 64, 64) == 6);                                                       /* a linear window is linear */
        ps5_zc_desc_fill(c, win, 0x10000, 64, 64, 256, VK_FORMAT_B8G8R8A8_UNORM, PS5_ZC_IMAGE_NATIVE);
        c[PS5_ZC_FLAGS] = 0;
        CHECK(ps5_zc_desc_check(c, 64, 64) == 8);                                                       /* a native image is aliasable */
        ps5_zc_desc_fill(c, win, 0x10000, 64, 64, 256, VK_FORMAT_B8G8R8A8_UNORM, PS5_ZC_IMAGE_DUMB_WINDOW);
        c[PS5_ZC_LAYERS] = 2;
        CHECK(ps5_zc_desc_check(c, 64, 64) == 12);
    }
}

int main(void)
{
    test_image_table();
    test_ram_window();
    test_desc();
    printf("{\"test\":\"gpu-image-host\",\"checks\":%d,\"failures\":%d}\n", checks, failures);
    return failures ? 1 : 0;
}
