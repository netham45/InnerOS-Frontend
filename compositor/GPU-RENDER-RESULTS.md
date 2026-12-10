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

## E1 — native two-device direct-image alias (PS5 diagnostic)

The first signed foreground oracle entered with matching AppId/BigApp and a
12 GiB direct-memory query, but SDK `dlopen("/data/ps5wl/libvulkan.so.1")`
returned `error_code=0xffffffff` before allocation, Vulkan device creation,
image import, or VideoOut. Its BigApp exited through the app manager; the
console subsequently became unreachable. Evidence:
`~/lkl-kernel/artifacts/ps5-loader-review/g27-zero-copy-e1-foreground-wrapper-e8435c66-{driver-9586,body-9651}.log`.
That diagnostic wrapper must not be reused. The native oracle now links
`libvulkan.so.1` as a root `DT_NEEDED` DSO (as the already-working compositor
does) rather than calling `dlopen`. It links the compositor's own `safety.c`
and calls `ps5_safety_identify`, then after `ps5log_flush_wait(1000)` calls
that same `ps5_process_exit` on all signed foreground exits; it does not
duplicate Sony title-exit logic. The corrected signed-foreground E1 on g28
passed: PlayStation 5 RADV NAVI21, one 10 MiB direct-memory extent imported
as a B8G8R8A8 image in two Vulkan devices, GPU-produced image clear visible
through the second device (2,073,600 pixels, zero mismatches), direct unmap
and release both rc 0, wrapper and child EXIT 0; the console remained idle
and reachable afterward. Evidence:
`~/lkl-kernel/artifacts/ps5-loader-review/g28-zero-copy-e1-foreground-wrapper-1f157101-{body-9651,driver-9586}.log`.
This proves native cross-device aliasing of a deliberately allocated image,
not export of an actual virgl/Zink guest-rendered resource, 2D scattered
guest pages, or VideoOut composition. None of those may silently use a
copy-based fallback on the PS5 route.

## E2 — real gpud/Zink export + the compositor's importer (PS5 diagnostic)

`ps5wl-zink-export` (`tests/zink-export-oracle.c`, foreground wrapper
`ps5wl-launch-diag.elf`, log port 9651) runs the production path without a guest:
in-process gpud (vrend over Zink over RADV) with a Venus direct pool; a vtest
client creates a SCANOUT-bound and a plain 1920x1080 virgl resource and renders
into both with a real virgl CLEAR stream (GPU fence retired through the vrend
fence callback); `SCANOUT_EXPORT` must refuse the plain resource and export the
live GL texture of the other; `ps5wl_gpud_scanout_acquire` must refuse a forged
descriptor; a separate VkDevice must read the GPU-written pixels through the
exported memory (E2a); then the compositor's own code (`ps5_zc_buffer_create`
+ wlroots patch 0010 + a render pass into a host-memory target) must sample
the same image, a second frame through the same import, and keep it after the
core release and the guest's UNREF until the compositor ticket is dropped
(E2b); finally both references leave, the pool slice returns and gpud drains.
It needs the installed Mesa/gpud DSO set (`/data/ps5wl`) from the installer of
the same build.

**PASS on the console (g33, `5ebc11f3`, 47 `E2 ok`, `E2 RESULT PASS failures=0`,
installer `10ee7504`)**: the guest-style CLEAR into the SCANOUT-bound resource
exported (1920x1080 R8G8B8A8 optimal, ALIAS|MUTABLE, phys on the direct pool),
the plain resource was refused, a forged descriptor was refused, a separate
RADV VkDevice and the compositor's own `ps5_zc_buffer_create` + wlroots patch
0010 import sampled the GPU-written frames with 0 mismatches (2,073,600 pixels
each, three frames through one import, including after the core release and
the guest's UNREF), and every reference left returned the pool slice. Failed
iterations that found the causes (all fixed and re-proven): g29 hint cleared
before Zink's lazy image creation; g31 exporter modifier word 0 instead of
DRM_FORMAT_MOD_INVALID; g32 the oracle's own expected XRGB words. Host
reproductions: `gpu-server/tests/zink-scanout-export-host.sh` and
`compositor/tests/zc-import-host.py` (Zink over lavapipe as a host test driver
only). Still unproven: 2D (dumb) scanouts (fail closed), VideoOut flip of the
imported image, the full guest session.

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
the measured native context+64 adapter. SIGPIPE is now also fatal. First-frame
dispatch was corrected to wait for an initial pending flip; that source-based
candidate alone did not cure the next capture. STOP/EXIT use emergency writes,
and bounded diagnostics include the client's register/stack/module collector.

## E3 — instrumented capture and idle-flip fix (2026-10-17)

Driver161/child162 stopped with a captured **scene commit failure, EXIT2**, not
a captured native fault. The first1920×1080 demo commit arrived at20344435ms,
between idle flip18 at20344433ms and its expected completion at20344450ms.
The backend had marked its own hardware flip pending but not the wlroots
`output.frame_pending` flag. Client damage could therefore queue an idle render
while the hardware flip was pending; backend commit then correctly rejected it.
Evidence remains in`e3-capture.log:94-98`; the first silent failure remains
historical rather than being relabeled as a proven native crash.

Idle reflips now set both pending flags. Real wlroots scheduler assertions in
`tests/vulkan-compositor.c` reproduce the unmarked-idle scheduling condition,
then prove marked pending work waits for frame completion. Full-output1280×720
direct-scanout-ON and forced-GPU host controls both completed demo120 and
simple-shm90 frames under ASan/UBSan. Neither reproduced the console rejection.
The direct-scanout control logged staging-allocation teardown warnings; the
forced-GPU control and accepted PS5 run did not. PS5 Vulkan disables scene
direct scanout so a full-output SHM surface is still GPU-composed.

**Authorized retry PASS**, driver166/child167,60-second foreground timer.
`e3-idle-fix/e3-capture.log` records more than2400 Vulkan compositions with
`no_cpu_tile_copy=1`, steady120-flip windows of2.002s (**59.940Hz**), and
VideoOutClose/Munmap/Release/DeleteEqueue0 followed by clean`EXIT0`. Two
synchronous screenshot requests add visible capture stalls; uninterrupted
whole-run59.94Hz is not claimed. The demo was killed before the timer ended.
Child/driver disappeared; keepalive105 and resident installer88 stayed healthy.

Both1920×1080 PNGs independently decoded with valid CRCs, the exact source
checkerboard colors at64,160 and96,160, and3496 cyan title pixels. Their decoded
RGB hashes differ, proving changing content; the first image was also opened
and inspected. Files and measured counts are in`e3-idle-fix/acceptance.json`.
Physical TV visibility remains unverified.

At composition frame1440, main-thread CPU averaged**291034ns/frame Vulkan**
versus**4530314ns/frame pixman** for the same fullscreen SHM demo,93.6% lower.
The pixman baseline is the separate accepted audio run
`build/ps5/evidence/audio/20261017T220755Z-pulse/foreground.log`; this is not a
fully controlled simultaneous A/B benchmark. After the demo is killed, idle
frames are excluded from that chosen comparison.

## E4 and shipping default

The first E4 harness stopped because a successfully launched Venus client
appeared as generic`payload.elf` PID174, not the assumed filename. It did submit
a1920×1080 vkcube surface; the compositor survived and cleanly exited0, and174
was already gone in the final healthy process list. No600-present, PNG or
kill/relaunch acceptance is claimed from that incomplete observation.
Evidence is preserved in`e4/`. The coordinator authorized one corrected retry:
identify by the client's own logged PID plus a new process-list entry, never
by the generic name. At that point the shipping pixman default and resident
installation remained unchanged.

**Authorized retry PASS**, driver176/child177. `e4-pid-fix/clients.json`
records own-port PID179 completing600 presents with validation_error0, PID180
killed while active after120 presents, and relaunched PID181 completing600
with validation_error0. Both600-frame clients were killed after Vulkan cleanup
during their existing30-second observer grace, not claimed as naturally
returned process exits. Every PID was new, correlated with its own log and
rechecked before forced kill; keepalive105 was never touched.

The two1920×1080 PNGs show the textured LunarG cube and contain6294 RGB colors.
Independent clients captured at the same120-frame orientation produced
identical pixels, as expected. The first image was opened and inspected.
The compositor logged1320 GPU compositions with`no_cpu_tile_copy=1`, completed
3554 flips, and ended with gpud stop0, VideoOutClose/Munmap/Release/DeleteEqueue0,
clean`EXIT0`, then driver`EXIT0`. Clients and foreground/driver disappeared;
only expected baseline processes, including PulseAudio168, remained.
Evidence: `e4-pid-fix/{compositor.log,clients.json,acceptance.json,*.png}`.

## GPU-default normal bundle cutover

The PS5 Meson option and build wrapper now default to Vulkan. An explicit
`PS5WL_RENDERER=pixman` build/runtime selection remains available; renderer
initialization errors do not silently fall back to CPU composition.
`env/run compositor/build.sh ps5 && env/run make -C launcher all` built the
normal no-timeout9530 bundle with the real PulseAudio asset, not a placeholder.

Installer183 replaced receipt-owned installer88 and registered the icon with
result0. The normal loopback icon handler launched compositor185 and automatic
demo186. Independent native simple-shm187 rendered, Venus188 completed600
presents/validation_error0 with an inspected cube PNG, and simple-shm resumed
after its removal. The app remained alive for**65.09seconds** after readiness.
PulseAudio168 was reused (`daemon already listening`) across these restarts.

The installed GPU demo and accepted pixman `clients/demo.png` match
**byte-exactly at2,042,880 pixels**, including text/checkerboard/cursor: only the
16 status rows containing the changing time/frame counters were excluded.
Both pre/post65-second simple-shm captures and the accepted pixman reference
match the original CPU paint formula at**2,072,448 pixels each, maximum RGB
delta0**. Only the32×36 software-cursor overlay was excluded; each image's
animation phases were recovered from three sample pixels and checked for
coherent time divisors before comparing the remaining full image.
Evidence: `shipping/{demo-pixman-comparison,simple-shm-source-comparison}.json`.

Clients were removed before shipping close189. SuspendApp, owned SIGKILL and
KillApp returned0; no BigApp remained (`0xffffffff`) and the helper logged
`EXIT0`. This forced shipping-close path is **not** a native compositor teardown
claim; clean native teardown is separately observed in E3/E4. Final`ps` contained
installer183, PulseAudio168 and unchanged keepalive105, with no app/client/helper.
`shipping/` contains installer/trigger/compositor/client/close logs, four PNGs,
acceptance JSON and artifact hashes. `artifacts.sha256` records the bounded
600/9654 acceptance-client build; after acceptance, the user-facing Venus cube
was rebuilt interactive/unbounded on9590. Its final hash is separately recorded
in`interactive-client.sha256`; that rebuild was not run on the console.
Physical icon selection, HDMI/input and speaker confirmation remain pending.

Diagnostics `ps5wl-scanout-e1/e2` have an independent55-second watchdog and
exit via`LoadExec("exit")`; E2 serves scanout capture on9531. The renderer's
host-memory timeline wait is bounded to two seconds.
The diagnostic uses a unique full-RGB coordinate texture, nearest filtering and
explicit linear input/output transfer functions. The GPU rendering comparison
allows one UNORM level per RGB channel (and logs its maximum error) because the
renderer-host work observed one-LSB conversion rounding. Coarse-coordinate
blue values are spaced four levels apart to distinguish 256-pixel bands.
This rendering tolerance does not weaken E0's byte-exact image-layout oracle.

These commands reproduce the ordered diagnostics; obtain the console baton
and coordinator authorization before console access, and stop on any surprise:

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
alone does not establish correct HDMI scanout. E4 and the installed normal
GPU-default preflight above passed automated acceptance; they do not replace
the outstanding physical TV/audio/input checks.

## 2D window access (g41, g42)

Windows from RAMMAP (reservation + raw PTEs) cannot be imported by RADV: the SDK's
GPU grant `sceKernelMprotect(CPU+GPU RW)` returns 0x8002000d (g42 path A) and
vkAllocateMemory fails with VK_ERROR_INVALID_EXTERNAL_HANDLE (g41). Ordinary SDK
direct-memory views of the donated runs (g42 path B, hwgl13x, no guest): three
physically non-adjacent runs back to back, 4 KiB write-back PTEs, mprotect rc 0,
LINEAR 1920x1080 B8G8R8A8 import with rowPitch 7680 = guest stride, GPU read and
GPU write of 2,073,600 pixels with 0 mismatches. This is the 2D scanout window.

## glmark2 run 1 vs run 2 (g40 R4s4R8, g43 R4s4R9), offline diff

Inputs: `A/g40-glmark2-r8-{1,2}.txt`, `A/g43-glmark2-r9-{1,2}.txt` (33 scenes each, two sessions, two back-to-back runs per session).
The 9530 logs do not cover either glmark2 window (g40 ends 8,130 s, g43 has the 10.515M-11.2246M ms gap and the continuous log starts at 11.4646M ms, after glmark2), so frame, fence and flip timing around the runs cannot be diffed; only the glmark2 outputs can.

Per scene FPS, run 2 / run 1 (scenes in output order, 0 = build use-vbo=false, 21 = ideas, 22 = terrain, 23 = shadow):

| session | scenes 0-21 | scene 22 (terrain) | scenes 23-32 |
|---|---|---|---|
| g40 | 0.99 falling to 0.79 (monotone-ish) | 2.25x | 7.5x to 8.1x |
| g43 | 0.93 falling to 0.75 | 4.68x | 7.7x to 8.3x |

- **The step is scene-locked, not time-locked:** both sessions flip at scene 22 (`terrain`), the 22nd of 33 scenes, ~20-30 s into a run.
- **Before the step run 2 is 7-25 % slower than run 1**, and the gap widens scene by scene: not a warm-up gain. It looks like a cost that grows during run 2 until it disappears at `terrain`.
- **Run 1 never leaves the plateau:** 172-186 FPS (5.4-5.8 ms) in every scene that is not geometry/fill heavy (texture, shading, bump, effect2d, pulsar, conditionals, function, loop), whatever its GPU work. Run 2 from `shadow` on is 1,376-1,447 FPS (0.70-0.73 ms) in the same scenes. 5.6 ms vs 0.7 ms = 8x, identical across both sessions.
- A per-frame cost independent of scene content that vanishes entirely (not partly) is a fixed per-frame round trip, not GPU work, shader compilation or the host cache (host cache +8 entries; guest cache unchanged). `terrain` (248 vs 533 FPS across sessions) shows run 2 at `terrain` is already partly freed.
- What the data cannot say: whether the round trip is in glmark2's swap (X/Present/kwin), the guest virtio-gpu path, the core's flush -> fence retire, or gpud's fence retirement. Hypotheses for G4, each tied to a counter in the default-off phase histogram below:
  (a) fence retirement is late: `fence submit_to_retire_us` p50 near 5 ms with `timeout_pending` high (the 20 ms fallback poll rather than the vrend sync thread's pipe) or `pipe` wakes slow;
  (b) gpud request time itself: `cmd=SUBMIT_CMD2` `vrend`/`lockq` stage p50 near 5 ms;
  (c) none of the gpud numbers explain 5 ms: the cost is upstream of gpud (guest / core / compositor presentation).
  (a)/(b)/(c) are separable from one run's lines.

## gpud phase histograms (default off)

`gpu-server/build.py ps5 --host3d --phase-hist` (host: `-Dphase_hist=true`) compiles `PS5WL_GPUD_PHASE_HIST`; the ordinary archive contains none of it. Every 15 s the watchdog prints deltas:

- `gpud phase-hist interval_ms=N cmd=<SUBMIT_CMD2|SUBMIT_CMD|TRANSFER_GET|TRANSFER_PUT|RESOURCE_BUSY_WAIT|RESOURCE_UNREF|SYNC_WAIT|...> n=<count> wall_us p50 p95 p99 max avg stages(n,p50/p95/max_us): recv sockwait dispatch lockq bind vrend submit fence unbind ...` (stages that ran; `lockq` = wait for gpud's global virgl lock, `fence` = vrend fence creation).
- `gpud phase-hist ... fence n=<fences> submit_to_retire_us p50 p95 p99 max | retire_callbacks retired | accept-poll wake pipe timeout_pending timeout_idle socket pending_now`: vrend fence submit-to-retire latency, and what ended gpud's fence poll (`pipe` = vrend sync thread wake, `timeout_pending` = the 20 ms fallback fired with fences pending, i.e. a late or lost wake).

Percentiles are log2 bucket upper bounds in microseconds (never optimistic). No lock, no allocation, relaxed atomics in the worker threads and the vrend fence callback; one extra monotonic clock read per fenced submit. Tests: `tests/gpud-phase-hist.c` (arithmetic vs a sort-based reference, concurrent recorders; a mutated header makes it abort), `tests/vtest-phase-hist.py` (real gpud + vrend: 40 fenced submits give exactly 40 SUBMIT_CMD2 / SYNC_WAIT / fence-latency / retired counts, intervals are drained; a mutant that does not drain fails 3 checks; the ordinary build prints nothing).

On PS5 this build also emits `gpud submit-trace` lines in the same window:

- `type layer=virgl op=... name=... n=... avg_us=... max_us=... total_us=...`: every valid `VIRGL_CCMD` dispatch from the decoder through its GL error check. `type layer=native` is a separate set of timed GL and Zink sites.
- `slow rank=... ctx=... wire_ctx=... name=... vcmd=... words=... tsc=... wall_us=...`: the four slowest renderer batches/transfer transactions in the window. `ctx` is gpud's virgl context, not a Linux context ID; use the debug `name`, TSC times and command size to correlate a core `gpipe cmd-slow` record. A submit spans decoder execution and immediate fence creation; direct transfer GET/PUT includes vtest dispatch and reply.
- `top batch=... ctx=... layer=... rank=... op=... name=... arg=... offset_us=... wall_us=...`: the four longest spans in each layer of a retained batch; command `arg` is the wire length in dwords including the header; native `arg` is flush flags or upload size when available. Offsets are relative to `slow.tsc`. Timings are inclusive: a Vulkan wait can be inside a map, a draw and the batch, so don't add those rows together.

Native sites include GLSL compile/link, `glDraw`, pinned-buffer `glFinish`, Zink flush/finish, CPU waits for driver submits and compiler/cache jobs, read/write maps, uploads/staging copies, and Zink's Vulkan queue submit, timeline/fence waits, queue-idle, map, flush and invalidate calls. Zink does not issue `vkDeviceWaitIdle` in this Mesa pin. The callback is scoped to the caller thread; work on separate queue/compile workers is visible through the caller's timed waits, not falsely attributed to whichever batch happens to run concurrently. Legacy explicit vtest staging PUSH/PULL is refused on PS5; actual Zink uploads are instrumented. The driver uses TSC only when a sink is attached; no allocations or per-command logging. Thread-local counters merge once per batch after dropping the renderer lock. `tests/gpud-submit-trace.c` checks both layers and bounded ranking.

### Direct draw state (Superposition, v0.1.24 baseline)

In two steady 15 s windows of the 1280×720 Low VirGL run, about 1.23M
`DRAW_VBO` commands took 7.4 s of host wall time per window, including
4.0 s inside GL draws. The remaining time includes renderer state setup,
validation and instrumentation. Direct draws do not consume the indirect
argument or draw-count buffers. Vrend now binds those only for indirect
draws and clears the bindings after use, preserving indirect drawing without
sending zero binds on the direct path.

On the host, three focused GLES 3.1 compute→indirect draw cases passed
before and after (arrays and two indexed variants). A paired 60k direct
draws/batch, virpipe → gpud → Zink/lavapipe microbenchmark measured
0.717 → 0.703 µs per draw (−2.0% median, 10 batches per variant;
ranges overlap).

On the PS5, frontend v0.1.25 with the fix and v0.1.24 without it used
the same v0.1.53 kernel. The first patched attempt made no progress
after `Benchmark running`; a retry with verified X11 focus rendered.
In the matched 37 s interval, X Present copy completions were
83.11/s before and 80.89/s after. Over two steady native windows
per build, `DRAW_VBO` averaged 6.006 → 6.090 µs/draw and the
remainder after subtracting nested `glDraw*` averaged
2.725 → 2.708 µs/draw (−0.6%, overlapping windows).
This did not demonstrate a PS5 throughput improvement; one run per
build is insufficient to attribute the lower Present rate to the patch.

## PS5 GPU wire capture (default off)

`PS5WL_GPUD_TRACE_PATH=/data/ps5wl/captures/<name>.p5g` arms a diagnostic
capture, subject to the required decimal `PS5WL_GPUD_TRACE_LIMIT_BYTES` and
source/RADV SHA-256 receipt variables. `gpu-server/build.py ps5 --capture`
uses a 3 GiB limit and a diagnostic capture name. The name is metadata only:
gpud listens on PS5 TCP port **7727**, and the PC saves the socket byte stream
directly to `<name>.p5g`; nothing is created in `captures/` on the PS5.
The stream retains the exact little-endian `P5GTRC1` header and ordered
56-byte records with their raw payloads. Only an `END` record certifies a
complete capture; `INCOMPLETE`, EOF or stream failure means no replay.
RAM queue capacity is 72 one-MiB chunks; if the PC never connects or cannot
keep up, gpud logs the failure and dropped records/bytes. Connect the PC
before triggering capture.
Run `tools/gpu-capture.py <PS5-IP> --wire gpud.p5g` on the PC after gpud
starts and before submitting GPU commands.

## PS5 GPU timeline (frontend v0.1.13 diagnostic)

`PS5WL_GPU_TIMELINE=1` enables `--phase-hist`, the bounded virgl trace
backend, libepoxy's generated GL/EGL calls, the Zink Vulkan dispatch table
and RADV's native `u_trace` GPU timestamp ranges. It is off in normal builds.
On startup `gpu timeline: armed` reports two TCP listeners on the PS5:
CPU `7728` and Mesa GPU JSON `7729`. Connect a PC collector to both before
the 60-second capture window and save each raw stream as
`timeline-<epoch>-<pid>.cpu` and `timeline-<epoch>-<pid>.gpu.json`.
The CPU stream uses unchanged `P5TL1` tab-separated rows; the GPU stream
uses Mesa's unchanged `print_json` array. Neither artifact is written on the
PS5. If the PC is absent or stops reading, bounded buffers drop bytes/events
and gpud logs `incomplete` with drop counts; never accept a partial stream as
a complete trace. The GPU JSON stream closes when gpud shuts down after
Mesa contexts drain, not at the end of the six-second window.
Run `tools/gpu-capture.py <PS5-IP> --timeline timeline` on the PC after
gpud starts and before the capture window; it saves `timeline.cpu` and
`timeline.gpu.json`.

```sh
tools/gpu-timeline.py timeline.cpu timeline.gpu.json --tsc-khz 1596300 \
  > overview.chrome.json
```


Use the measured `gpipe cmd-clock tsc_khz` for that boot. Open the resulting
Chrome Trace Event JSON in [Perfetto](https://ui.perfetto.dev). CPU tracks are
per native thread: a gpud submit contains virgl scopes and GL work; Zink's
Vulkan API calls include its own worker threads. The RADV track is GPU time,
not CPU time spent calling Vulkan. The clock marker reports how precisely
the CPU and GPU clocks were aligned, and includes dropped or open CPU scopes.
RADV records GPU-visible command ranges, not individual shader instructions.
GPU timestamps use diagnostic flushes and perturb execution; compare stall
magnitude with the ordinary phase histogram before drawing conclusions.
Optional `--kwin` adds guest `strace -ttt -T -e ioctl` (requires a guest
wall-clock/TSC anchor). It does not capture guest GL arguments or replace a
guest apitrace run. RGP/SQTT is not enabled: the PS5 winsys here cannot take
the stable-PSTATE profiling lock.

## Input (plan G8), host side

`sh compositor/tests/input-g8.sh` (three tests, all PASS):

- `guest-pointer-route.c` (the code `ps5wl.c` runs while the guest owns the pointer, now in `guest_pointer.c`: `ps5wl_guest_pointer_route_motion/_absolute`): 2,000,000 random native deltas incl. fast sweeps: the surface position equals the clamped integer sum at every step (position error 0); stale MOVE_CURSOR feedback interleaved with native samples never moves it (no rebase); a 100,000 px sweep moves the full distance, reversal at an edge responds at once (no resistance, no dead zone); the guest toplevel origin only shifts coordinates; absolute positions and resize bounds. Mutants (clamp to width instead of width-1) fail it.
- `input-path-host.c` (`backend/ps5/input.c` unmodified, fake SDK, real timer, real wlroots pointer/keyboard): mouse records of one poll sum exactly into one motion event; 400 polls x up to 64 records lose nothing; button edges 272/273/274 and release by an invalid record; wheel/tilt; no acceleration is applied (unaccel == delta); the background gate (foreground app polled every 250th poll) stops device reads and releases a held button once and input resumes; DualSense touch samples arrive at `hooks.guest_input` exactly as `pad_events` maps them (5000,3000 clamps to 1919,1079), a guest-owned pad never moves the host pointer; without a guest the pad is a x1.5 relative pointer; Options+Share requests quit once.
- `pad-touchpad-model.c`: 300,000 random touch samples (2 MT slots, id reuse, SDK record reordering, a third finger, out-of-range coordinates) through the pad mapper into an evdev MT model: slot state, tracking ids, positions (identity mapping 0..1919 x 0..1079), BTN_TOUCH/TOOL_FINGER/TOOL_DOUBLETAP, ABS_X/Y primary pointer and BTN_LEFT equal the SDK sample after every sample; no frame ever carries a new tracking id without both coordinates; the four corners arrive exactly. A mutant clamping to 1920 fails it.

The input path test also covers keyboard and mouse opening with a sole logged-in PS5 profile when the foreground ID is invalid, deferring the opens when multiple profiles are logged in until a foreground profile is selected, and resolving a new profile when the fallback profile signs out before a failed open can be retried.

Findings (not in the compositor):

1. **Core pointer scaling is off by one pixel on 55 of 1920 x positions and 19 of 1080 y positions** if the guest reads the tablet axis the libinput way (`abs * extent / 32768`, floor): `scale_abs` in `lkl-kernel/core/dev/dev_gpu_wl.c` floors `fixed*32767/((extent-1)*256)`; pixel 1..8 etc. land on the pixel before (guest cursor one pixel left/up of the PS5 pointer there). Reading it with extent-1 scaling it is exact. Rounding UP, `abs = ceil(p*32767/(extent-1))`, is exact for every pixel of both axes under all three readings (libinput floor, extent-1 floor, extent-1 round; exhaustive, asserted in `guest-pointer-route.c`), so which convention the guest's X stack uses no longer matters.
2. **The guest touchpad advertises no resolution** (`dev_input.c`: "unspecified resolution", ABS ranges 0..1919 / 0..1079). Without it libinput assumes a small default pad (about 69 x 50 mm, from its source; to be confirmed on the console with `libinput list-devices`), so a physical 16:9 pad is read with a different assumed aspect (vertical finger movement scales differently from horizontal) and acceleration is tuned for the wrong size. Advertising a resolution (units/mm, same on both axes since the SDK range is square-pixel 1920x1080; the DualSense pad is about 30 units/mm) is a core change.

Not provable on the host (console check list): the guest cursor pixel at a few scripted positions (`SCRIPTED_INPUT` build; `xdotool getmouselocation` on a test image vs the compositor's logged surface position, including pixels 1..8 and the far edges); `libinput list-devices` for the virtio touchpad (Size, tap/scroll capabilities) and a `libinput record` of a swipe; the real SDK touch range and report rate (`INPUT_CORRELATION=1` run: min/max of touch x/y over edge-to-edge swipes); the visible cursor sprite vs the logical position after 200 ms (screenshot); pointer feel (guest acceleration) which no host test judges.
