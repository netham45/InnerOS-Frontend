# wlroots PS5 Vulkan interop

The patches apply in numeric order to the checksum-pinned wlroots **0.20.2**.
Patch 0005 makes DMA-BUF memory/fd/modifier/foreign-queue interop an optional
bundle and adds host-pointer render targets. Patch 0006 restricts the existing
SDK libc compatibility dependency to FreeBSD so the **same patches** build on
Linux. Patch 0007 selects the pinned `vulkan-headers.pc` on PS5, rather than
propagating an ICD `-lvulkan` dependency into the executable; entry points come
from the compositor's generated trampolines over the process-owned RADV handle.
Pixman, shm textures and normal Linux DMA-BUF rendering remain available.

## Instance ownership

```c
#include <wlr/render/vulkan.h>
struct wlr_renderer *wlr_vk_renderer_create_with_instance(
    VkInstance instance, VkPhysicalDevice physical_device);
```

The physical device belongs to the supplied Vulkan 1.1-or-newer instance. The
renderer creates and owns a separate logical device and graphics queue. It never
opens a DRM node and reports DRM fd `-1`. The caller **owns the instance** and
must keep it alive through renderer destruction. All entry points must resolve
to the same driver that created that instance; the compositor's generated
trampolines and GPU-server loader provide this on PS5.

## Allocator/buffer ABI (private ps5wl extension)

`<wlr/types/wlr_buffer.h>` defines `WLR_BUFFER_CAP_HOST_MEMORY = 1 << 3` and:

```c
struct wlr_host_memory_attributes {
    void *data;
    size_t size;
    uint32_t format; /* DRM FourCC */
    bool scanout;
};
bool wlr_buffer_get_host_memory(struct wlr_buffer *,
    struct wlr_host_memory_attributes *);
```

An allocator advertises this capability and returns buffers implementing
`wlr_buffer_impl.get_host_memory` from `<wlr/interfaces/wlr_buffer.h>`. The
attributes are borrowed, immutable and valid until buffer destruction. Buffer
`destroy` must call `wlr_buffer_finish()` **before freeing/unmapping the
allocation**, allowing renderer addons to release imported Vulkan memory first.

The memory contains an **optimal-tiled Vulkan image**, not a linear pixel
array. Do not expose it through `begin_data_ptr_access`. `data` and `size` must
meet `minImportedHostPointerAlignment`; the address must also satisfy the
image's memory alignment and `size` must cover its full memory requirements.
The renderer intersects image and host-pointer memory-type masks and selects
host-coherent memory. Undersized, misaligned and incompatible allocations fail
rather than allocating a hidden replacement. Host-capable renderer construction
advertises renderable formats with `DRM_FORMAT_MOD_INVALID` (implicit tiling).

`scanout=true` chains Mesa's **private** `wsi_image_create_info` (sType
1000001002, `scanout=true`, `blit_src=false`). Its ABI is copied from the pinned
Mesa 26.2.0 `src/vulkan/util/vk_internal_exts.h:35-42`; RADV consumes it in
`src/amd/vulkan/radv_image.c:1789-1791`. This is not a public Vulkan extension
and must not be used with arbitrary drivers. The host test leaves it false.

The image uses `VK_EXT_external_memory_host` and is imported once per buffer,
with framebuffers cached as renderer addons. Host targets skip sync_file
acquire/export, use `VK_QUEUE_FAMILY_IGNORED`, and are **submitted without a CPU
wait**: `wlr_render_pass_submit` returns once the work is queued. The caller owns
completion: `wlr_vk_renderer_host_submit_point()` is the timeline point of the
newest host-target submit and `wlr_vk_renderer_host_wait(renderer, point,
timeout_ns)` blocks (callable from any thread) until it completed. The buffer
must not be flipped, read back, handed to a client or have its memory released
before that. ps5wl waits on a worker thread (`backend/ps5/render_wait.c`, bounded
to two seconds), so the Wayland dispatch thread never sleeps in the GPU wait.
A failed or timed-out wait means the caller must stop using the device and retain
all possibly in-flight allocations; PS5 diagnostics exit via `LoadExec("exit")`
without tearing them down.
Timeline-fd signaling is not supported for host targets. A texture created from
a rendered host buffer borrows its image, retains the buffer and supports both
sampling and the screencopy readback API without copying through a CPU target.

Teardown order is renderer idle/destroyed, VideoOut unregister/close, then
allocation release. Never free memory while the GPU or VideoOut can access it.

## Builds and host regression

PS5 wlroots uses `-Drenderers=vulkan` in `deps/ps5/build.py`. Native shader
compilation uses the container's existing glslang package (observed version
16.6.0); no environment package change is needed. Vulkan metadata on PS5 comes
from the pinned RADV install. Build dependencies and the shader compiler only
through `env/run`.

Patch 0011 checks Wayland feedback device IDs and format indices in release
builds and compiles the internal texture bounds assertion only in debug
builds.

```sh
env/run deps/ps5/build.sh --only wlroots
env/run python3 compositor/tests/vulkan-host.py
```

The regression creates an isolated **static, ASan/UBSan-instrumented** wlroots
build under `build/host/vulkan-test`, from the verified source archive and all
PS5 patches. It uses the pinned Mesa headers/registry and generated compositor
trampolines to load `build/host/venus/lib/libvulkan_lvp.so`, never a system
Vulkan loader or ICD. Prerequisites are the pinned host dependency sysroot and
`env/run deps/mesa/build.sh host --driver venus`.

`PS5WL_NO_EXTERNAL_FD=true` is mandatory: the test checks that exactly the
expected missing memory/fence/semaphore-fd and modifier extensions are absent.
The fake allocator uses 16-KiB-aligned malloc allocations. It compares 32
headless frames (XRGB/ARGB, eight transforms, disjoint clipping, opaque shm
pattern textures and premultiplied blending) with pixman at RGB tolerance 2/255.
Integer texture scaling avoids ambiguous nearest-filter half-texel tie breaks.
Linear-light blending cases use saturated premultiplied colors: pixman does
not implement general Vulkan color-management semantics. A separate real
Wayland client captures both renderer servers through wlr-screencopy and
compares PPM output with the same tolerance. Images and server logs remain in
`build/host/vulkan-test/`. This is host coverage, not proof of PS5 GPU layout,
VideoOut behavior or audible output.

Observed host run (2026-10-17): `env/run python3
compositor/tests/vulkan-host.py` exited 0 with ASan leak detection and UBSan
enabled. The 32-frame comparison reported maximum RGB error **1/255**; the
real Wayland screencopy comparison reported **0/255**. The renderer has no DRM
fd and the five masked fd/modifier extensions were absent in that run.

## linux-dmabuf over host memory (patch 0008)

A Linux guest (the LKL kernel) reaches this compositor only through
`zwp_linux_dmabuf_v1`, and it has neither a DRM device nor DMA-BUF import. The
guest's "dma-bufs" are FreeBSD shared-memory objects (the blobs of its GPU
allocations; `docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md` 3.11). Patch 0008 adds

```c
struct wlr_linux_dmabuf_v1 *wlr_linux_dmabuf_v1_create_host_memory(
    struct wl_display *, uint32_t version, dev_t main_device,
    const struct wlr_drm_format_set *formats,
    int (*wait_idle)(int fd, void *data), void *data);
```

The global needs no DRM node (`main_device` is only reported to clients).
Single-plane LINEAR buffers are accepted; every other buffer is answered with
`failed`. They are read through the buffer's data pointer access, exactly like
`wl_shm` pixels (a Vulkan renderer that cannot import DMA-BUF now takes a dmabuf
buffer as pixels), and `wait_idle` runs before each read: ps5wl passes
`ps5wl_gpud_wait_resource_idle()`, which returns once the GPU work the guest
had submitted on that object has retired. `PS5WL_NO_LINUX_DMABUF=1` keeps the
global off. Tests: `clients/tests/dmabuf.py` (headless pixman ps5wl, two plane
offsets, repaint, negative cases) and the linux-dmabuf step of
`compositor/tests/vulkan-compositor.py` (ASan, host-memory Vulkan renderer).

Patch 0009 sends the linux-dmabuf device numbers (feedback `main_device` and the
tranche `target_device`) as 64-bit values whatever the compositor's own `dev_t`
is: the clients are Linux processes that assert an 8-byte array, and the PS5
(FreeBSD 11) has a 4-byte `dev_t`. The FreeBSD build recipe of the VM gates
(`fixtures/ps5wl_freebsd/build.sh` in the LKL repository) builds ps5wl with the
same patch set natively and runs it as the outer compositor.


Patch 0014 keeps host-memory targets in one pass, also when a pass has no color
transform (the empty buffer of a modeset): the two-pass default left an FP16
blend image of 64 MiB at 4K behind for the whole session. Content without a
description of its own is decoded with the sRGB curve the target is encoded
with, so its values arrive unchanged. Test: `compositor/tests/vulkan-host.py`.

Patch 0015 frees a texture at its destruction when the GPU is done with it.
wlroots freed it when a later frame took a command buffer, so the memory of a
powered-off guest's last screen buffer was never let go. Test:
`compositor/tests/zc-scanout-host.py`.

Patch 0010 adds the PS5 zero-copy presentation importer. A
`wlr_host_memory_attributes` with `sampled_image` set does not describe packed
CPU pixels but the *same* optimal-tiled GPU image another RADV device already
rendered (the Wayland global `ps5_zc_scanout` hands in a gpud-validated, pinned
direct-memory mapping of the guest's scanout resource together with its exact
`VkImageCreateInfo` words). `vulkan_texture_from_buffer` then creates the image
with the exported flags/usage/tiling plus the RADV scanout hint, binds a
host-pointer import of the mapped extent (`VK_EXT_external_memory_host`,
dedicated to the image) and samples it. No staging buffer, upload or readback
exists on this route; a descriptor that does not meet the image requirements is
refused (the compositor then fails the image, never copies it).

The same importer also takes `vk_tiling = LINEAR` (the 2D/dumb scanout): a
gpud-mapped window over the guest's own CPU-written pixels. It requires no
alias bit and no scanout hint, and the image's `rowPitch` (queried with
`vkGetImageSubresourceLayout`) must equal the guest stride exactly; any
mismatch is refused, never repacked or copied.

Patch 0013 lets a backend draw the pointer itself. With `set_cursor_pixels` in
its `wlr_output_impl` it gets the pixels of a cursor image of up to 128x128
(kept beside the texture), and a cursor move asks for no frame. The scene calls
`composite_reads` for each buffer a composite is made of, so the backend can take the
pointer out of a buffer the renderer may read. An sRGB output transform no
longer rules direct scanout out: sRGB buffers shown as is are what the composite
would be. PS5 side: `compositor/src/backend/ps5/shown_pointer.h`.
