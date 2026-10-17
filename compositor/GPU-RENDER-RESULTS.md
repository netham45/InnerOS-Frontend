# GPU composition experiments

## E0 — RADV PS5 host-model tile oracle (2026-10-17)

**PASS**, native build and execution inside the pinned `env/run` container.
Reproduce with `bash compositor/tests/scanout-oracle.sh`.

The oracle creates a 1920×1080 `VK_FORMAT_B8G8R8A8_UNORM` optimal image,
chains `wsi_image_create_info.scanout=true` and host-allocation external-memory
handle metadata, imports a 10 MiB aligned host allocation, and writes a unique
coordinate pattern with `vkCopyMemoryToImage`. It compares all 2,073,600 pixel
words against the production `tiling.h` addressing; it does not compare two
copies of the tile formula. No GPU submission is made on the host model.

Observed output:

```text
device=PlayStation 5 GPU (RADV NAVI21)
image_bytes=8847360 alignment=65536 host_alignment=16384 extent=10485760
E0 pixels=2073600 mismatches=0 maximum_byte_end=8830976 tile_extent=8912896 RESULT PASS
```

The image footprint is 8,847,360 bytes, below each 10,485,760-byte scanout.
The 65,536-byte image alignment and 16,384-byte host-import alignment both
fit the backend's 2 MiB allocation base and 10 MiB per-buffer spacing.
RADV additionally printed `ac_compute_device_uuid's output is based on invalid
pci bus info.`; the emulated PS5 device has no real host PCI identity.

Sources: pinned Mesa 26.2.0 + pacbrew pin in `deps/versions.lock.json`,
`src/vulkan/util/vk_internal_exts.h:35-42` (private scanout ABI),
`src/amd/vulkan/radv_host_image_copy.c:92-112` (CPU image-copy implementation).
Oracle source: `tests/scanout-oracle.c`.

## Shared Vulkan runtime — host regression (2026-10-17)

The compositor's generated core `vk*` trampolines and vkr acquire the same
process-owned loader handle. The handle is retained until process exit;
individual vkr contexts relinquish their reference without `dlclose`.
Devices, imported memory and SHM still follow bounded idle/drain teardown.
This prevents a vkr context teardown from unloading code used by composition.

Executed:

```text
env/run python3 gpu-server/build.py host --sanitize
# build and install succeeded
env/run python3 gpu-server/tests/safe-teardown.py --sanitize
idle: teardown=0.082s mappings-before=5 preserved=False exit=0 PASS
pending: teardown=2.012s mappings-before=5 preserved=True exit=1 PASS
```

The idle case destroys its SHM while retaining the process-owned Vulkan DSO;
the blocked submission retains all GPU-referenced SHM and refuses new work.
The test checks ASan/UBSan output. The generated core Vulkan trampolines also
compiled with `clang -std=c11 -Wall -Wextra -fsyntax-only` against the pinned
Mesa Vulkan headers.
The current PS5 RADV DSO exports all 83 direct `vk*` calls found in the patched
wlroots Vulkan C sources (`nm -D --defined-only` comparison); no missing
entry-point export was found. Extension calls remain proc-address dispatched.

## Pixman host fallback (2026-10-17)

`env/run compositor/build.sh host`, `env/run compositor/tests/smoke.sh` and
`env/run python3 clients/tests/smoke.py` passed. The real `simple-shm` and demo
clients presented 93 and 90 frames respectively. Screencopy produced six
1280×720 images; the demo input check measured 149 trail pixels and 80 typed
glyph pixels. Virtual keyboard/mouse and fullscreen transitions passed; both
clients and the compositor exited zero. Evidence is under
`build/host/clients/evidence/`. This is host pixman evidence, not PS5 Vulkan.


## PS5 build and loader gate (2026-10-17)

The initial shared compiler/header-overlay failure was resolved by the
coordinator. Subsequent PS5 builds passed through `env/run`: Mesa RADV,
wlroots Vulkan (patches0001–0007), gpud and the bounded compositor/diagnostics.
Mesa now installs its checksum-pinned Vulkan headers and header-only
`vulkan-headers.pc`. wlroots uses that package rather than the ICD's
`-lvulkan`, which otherwise propagated through `wlroots.pc` even after a
Meson partial-dependency conversion. `readelf -d ps5wl-scanout-e1` shows only
SystemService, kernel and libc dependencies; there is no Vulkan `DT_NEEDED`.

An old compositor Meson option store initially rejected newly added options
before processing `--wipe`; a one-time `meson setup --wipe` without those new
`-D` arguments refreshed it, then the normal build wrapper passed.

## E1 — foreground scanout import, no VideoOut (2026-10-17)

**PASS.** Isolated launcher driver127 started child128; its disappearance and
a healthy post-run process list were observed. Keepalive105 and installer88
were not modified. Logs: `build/ps5/evidence/gpu-render/e1.log` and
`e1-after-ps.log`.

Both 10 MiB direct allocations (type12 first, then type3) mapped at0x203200000.
For each type, the patched wlroots Vulkan renderer cleared and drew the full
coordinate texture into a scanout image. Both submissions succeeded; all
2,073,600 readback RGB pixels matched **byte-exactly**, maximum channel delta0.
Unmap/release returned0 for both allocations. The log ended `E1 RESULT PASS`
and `EXIT 0`; no VideoOut call was made.

## E2 — first attempt (2026-10-17)

**STOP at teardown; not an E2 acceptance pass.** Driver130 started child131.
All three type12 buffers (30 MiB total, 10 MiB each) registered successfully
with attribute`0x8000000022000000`. GPU clear/draw succeeded for each buffer;
all three full readbacks had zero mismatches and maximum channel delta0.

The9531 PNG is `build/ps5/evidence/gpu-render/e2.png` (1920×1080,
6,240,291 bytes). A separate stdlib PNG decode compared every RGB pixel with
the coordinate formula: **2,073,600 pixels, zero mismatches, maximum delta0**.
The image was also opened and inspected. This is CPU scanout-capture evidence;
the physical TV check remains pending, and no HDMI result is invented.

The900-flip loop reached teardown. Periodic markers after the screenshot show
360 flips at6.451s and840 at14.459s:480/8.008 = **59.940Hz**. The synchronous
screenshot service blocked the loop for part of the earlier interval, so the
whole-run average was lower (840/14.459 =58.096Hz); it must not be reported as
uninterrupted59.94Hz. Raw log: `build/ps5/evidence/gpu-render/e2.log`.

After renderer destruction, `sceVideoOutUnregisterBuffers(video,0)` returned
**`0x80290009`**. The diagnostic stopped immediately with `EXIT 1`, retaining
the VideoOut/direct allocation until `LoadExec("exit")` rather than freeing
possibly referenced memory. No subsequent explicit close/unmap/release
success is claimed. Child131 disappeared; the post-run process list was
healthy and contained only the unchanged keepalive105/installer88 among owned
processes (`e2-after-ps.log`). The console baton was returned to AudioProbes.

This nonzero unregister result also exists in historical CPU-backend runs
(`launcher/README.md:441-448`, `build/ps5/evidence/compositor-fd-fixed.log:5092`);
its presence there is not proof of a successful unregister and is not used
to suppress the E2 failure.

The pinned [SDL PS5 source at
ee4c47dc0d617b3bc8f35108f9956baf228a1322](https://github.com/ps5-payload-dev/SDL/blob/ee4c47dc0d617b3bc8f35108f9956baf228a1322/src/video/ps5/SDL_ps5video.c)
uses `PS5_VideoQuit`: close VideoOut, release direct memory, delete equeue,
without an explicit unregister. The coordinator explicitly adopted that
close-owned-registration contract and authorized a retry; the first failure
above remains preserved rather than relabeled as a success.

## E2 — authorized close-only retry (2026-10-17)

**PASS.** Driver136/child137; `e2-close.log` records three successful GPU
draws, each2,073,600 RGB pixels with zero mismatches and maximum channel delta0.
The900-flip loop completed. After the capture interval,120-flip windows were
2.002s (59.940Hz). The9531 PNG `e2-close.png` is1920×1080/6,240,291bytes.
Teardown destroyed the renderer, then logged VideoOutClose0, Munmap0,
ReleaseDirectMemory0, `E2 RESULT PASS` and `EXIT 0`. Child137 disappeared and
`e2-close-after-ps.log` was healthy, with keepalive105/installer88 unchanged.
This is automated acceptance; physical TV checks remain pending.

## E3 — first attempt and offline diagnosis (2026-10-17)

Driver139/child140 initialized RADV, registered the three scanouts and
successfully GPU-composed the initial output (`no_cpu_tile_copy=1`).
Installed-style autostart submitted demo141. Child140 disappeared about256ms
after readiness, without EXIT/FATAL/teardown markers. The planned independent
simple-shm launch produced generic payload143 rather than the expected named
client. The ladder stopped; only owned141/143 were killed, and post-cleanup
`ps` was healthy (keepalive105 untouched). Evidence: `e3-vulkan.log` and
`e3-failure-cleanup*.log`. No GPU-compositor PNG or CPU comparison was obtained.

Offline investigation runs the actual production compositor/scene on patched
ASan wlroots and fd-masked lavapipe (`PS5WL_NO_EXTERNAL_FD=true`) using a
host-memory-only allocator: `env/run python3 compositor/tests/vulkan-compositor.py`.
It starts the same demo through the compositor's startup path, captures its
first wl_shm composition, then exercises simple-shm. Direct scanout is disabled
so all scene frames use Vulkan. Logs/capture remain in`build/host/vulkan-test/`.

The forced-composition host ASan/UBSan run passed: demo120 and simple-shm90
frames, zero reported sanitizer findings and clean compositor exit. The actual
1280×720 GPU screencopy contains both source checkerboard colors and more than
500 cyan title pixels (not an all-black image). Command/result: artifact1441;
`compositor-first-client.log` and`compositor-demo.ppm` are retained.

The original safety handler already covered SEGV/BUS/ILL/ABRT/FPE/SYS and used
the measured native context+64 adapter. It did not cover SIGPIPE. A separate
non-signal exit path was found: `first_frame` emitted while the initial GPU
clear's flip was pending; another commit could be rejected, invoking immediate
LoadExec before the queued STOP message drained. That cause is a source-based
candidate, not a captured crash claim. First-frame dispatch now waits for the
pending flip's completion. STOP/EXIT use emergency writes, SIGPIPE is contained
as fatal, and bounded diagnostics include the Vulkan client's extended
register/stack/module collector. The coordinator authorized one capture rerun
after AudioProbes/PulseBuild returns the console baton.

## E4 and shipping default

**Not run.** E3 has not passed. There is no E4 Venus acceptance, GPU-default
installation, automated normal-app launch or shipping-close claim. The
resident installation was not replaced. Pixman remains the shipping default.

Diagnostics `ps5wl-scanout-e1/e2` have an independent55-second watchdog and
exit via`LoadExec("exit")`; E2 serves scanout capture on9531. The renderer's
host-memory timeline wait is bounded to two seconds.
The diagnostic uses a unique full-RGB coordinate texture, nearest filtering and
explicit linear input/output transfer functions. The GPU rendering comparison
allows one UNORM level per RGB channel (and logs its maximum error) because the
renderer-host work observed one-LSB conversion rounding. Coarse-coordinate
blue values are spaced four levels apart to distinguish 256-pixel bands.
This rendering tolerance does not weaken E0's byte-exact image-layout oracle.

These are the exact commands used/prepared, not permission to bypass the
stopped E2 gate; obtain the console baton and coordinator authorization first:

```sh
# E1: no VideoOut. Stop on any failure, mismatch or missing EXIT 0.
PS5WL_DIAGNOSTIC_LOG_PORT=9650 launcher/test.sh --diagnostic-elf \
  build/ps5/compositor/ps5wl-scanout-e1
# E2: only after E1 passed; concurrently pull port9531 screenshot while live.
PS5WL_DIAGNOSTIC_LOG_PORT=9651 launcher/test.sh --diagnostic-elf \
  build/ps5/compositor/ps5wl-scanout-e2
# E3 build: bounded GPU compositor; normal bundle remains unchanged.
env/run env PS5WL_RENDERER=vulkan PS5WL_LOG_PORT=9652 PS5WL_TEST_SECONDS=60 \
  compositor/build.sh ps5
```

`tools/ps5ctl ps` is required before and after each foreground run. E3/E4 also
require killing clients before the timer ends. Capture CPU-per-frame values
from `composition_cpu` under the same client workload for Vulkan and pixman.
Human TV checks are recorded in `local://need-user.md`; a port9531 CPU capture
alone does not establish correct HDMI scanout. Installing a normal Vulkan
default and rebuilding the launcher (including the real PulseAudio asset)
remain gated on E4, rather than being silently shipped without console proof.
