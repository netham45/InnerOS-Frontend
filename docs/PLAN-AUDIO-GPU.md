# Plan: PulseAudio server and GPU rendering

Status: proposal, 2026-10-17. Builds on `PLAN.md`, `gpu-server/PLAN.md` and
`docs/PS5-DEV-GUIDE.md`. Research inputs (cited sources, inline below):
agents `AudioResearch` and `GpuCompositionResearch`. Labels: **[UNVERIFIED]**
means it needs a probe; **[INFERENCE]** means it is reasoning.

## Goals

1. **Audio.** A PulseAudio-compatible server on the console that:
   - listens on **TCP port 4713** (LAN, and later LKL guests);
   - listens on a **local unix socket** (`/system_tmp/pulse/native`);
   - plays through the console's audio output (`sceAudioOut`).
2. **GPU rendering everywhere.** Today these steps still run on the CPU:
   - the compositor composites with pixman;
   - it copies the frame into the tiled scanout buffer;
   - every Venus client copies GPU output into a `wl_shm` buffer;
   - lavapipe is a CPU Vulkan fallback.

   Target: the compositor composites on the PS5 GPU (RADV) straight into the
   scanout buffers, Venus clients present without the CPU copy, and lavapipe is
   only a fallback, never the default.

## Part A — PulseAudio

### A.1 Decisions

| Decision | Choice | Why |
|---|---|---|
| Server | **Upstream PulseAudio 17.0** (meson), minimal options | Full libpulse protocol compatibility (introspection, latency, stream flags). PipeWire's pulse layer offers no SHM and ignores cookies, and PipeWire passes eventfds between processes, which epoll-shim can't do on PS5. pulseaudio-rs is a Rust library with no shm and no PS5 Rust target. |
| Process | **Separate plain payload `ps5wl-pulse.elf`**, autostarted by the compositor through elfldr (loopback 9021, no fork) | A crash can't take down the foreground app. PA code paths include fork (daemonize/autospawn), which is crash-class inside the app. |
| Output | **New `module-ps5-sink`** (modelled on `module-null-sink`) | IO thread: `pa_rtpoll_run` (non-blocking) → `pa_sink_render_full(grain)` → blocking `sceAudioOutOutput`, which provides pacing. 48 kHz stereo, float or s16, grain 256 (5.3 ms). Port volume stays at 0 dB; PA does software volume. Close the port when the sink is suspended. |
| Listeners | `module-native-protocol-unix socket=/system_tmp/pulse/native` and `module-native-protocol-tcp port=4713 auth-ip-acl=127.0.0.1;<LAN ranges>` with `auth-anonymous=1` (or a cookie in `/data/ps5wl/pulse/`) | As requested. TCP copies audio through the socket; unix can use SHM. |
| Fallback | If `sceAudioOut` refuses a background payload: the sink pushes audio into an SHM_ANON ring passed over AF_UNIX to a small audio thread in the compositor, which owns `sceAudioOut`. | Keeps PA out of the app process either way. |
| LKL guests (later) | Guest `PULSE_SERVER=tcp:10.0.2.2:4713` through LKL's in-process libslirp | Needs no LKL changes (they're deferred). The supervisor connects from 127.0.0.1, which is already in the ACL. |

Sources:
- PA meson build and options: `meson.build`, `meson_options.txt` @17.0.
- SHM negotiation: `protocol-native.c` L2662-2705.
- Listener modules: `module-protocol-stub.c`.
- FreeBSD port patches: freebsd-ports `audio/pulseaudio/files`.
- sceAudioOut usage: ps5-payload-dev/SDL `src/audio/ps5/SDL_ps5audio.c`,
  prospero-win `native/pw_audio_ps5.c`, PS5_Vulkan `docs/RECIPES.md`.

### A.2 Build

- New pins in `deps/versions.lock.json`: pulseaudio 17.0, libsndfile (no
  external codecs), libltdl, speexdsp (for resampling 44.1 kHz clients to the
  fixed 48 kHz).
- The PS5 cross file must declare `system = 'freebsd'`, which skips
  libatomic_ops.
- Meson options: `-Ddaemon=true -Dclient=true -Ddatabase=simple`, with tests,
  docs and every optional integration disabled (alsa, avahi, bluez, dbus, glib,
  gtk, systemd, udev, x11, orc, openssl, soxr, webrtc-aec, jack, lirc, oss,
  tcpwrap). Keep `-Dspeex=enabled`.
- PS5 patches, under `deps/pulseaudio/patches/`:
  1. Compiled-in defaults: no argv/env from elfldr, runtime dir `/system_tmp/pulse`, state/cookie dir `/data/ps5wl/pulse`, built-in `default.pa`.
  2. User handling: skip `pa_drop_root`/`getpwnam` (no `pulse` user); never use system mode, which disables SHM.
  3. `memfd` replaced by `shm_open(SHM_ANON)` with fd passing, the path proven on PS5 (only if probe P6 shows named shm doesn't work).
  4. Either dlopen modules (`.so` linked through `cross/public-loader.dyn`) or a built-in module table for a single ELF. Probe P8 decides.
  5. Relevant FreeBSD-port patches (`core-util`, `thread-posix`, `proplist-util`).
- The `module-ps5-sink` source lives in `audio/module-ps5-sink.c`, built into the PA tree by patch.
- Host build of the same pins: the sink is swapped for `module-null-sink`, for protocol and CI tests.

### A.3 Console probes (bounded plain payloads; low risk; in order)

| # | Question | Pass criterion |
|---|---|---|
| P1 | Does `sceAudioOutInit/Open/Output` work from a **plain payload**? Try with (a) the compositor foreground and (b) no homebrew app foreground; user id `0xFF` vs `sceUserServiceGetInitialUser`. | Open returns a handle > 0, 10 s of 1 kHz tone, user hears it. |
| P2 | Accepted formats and grains: S16_STEREO (1), FLOAT_STEREO (4), 8-channel codes, grains 256–2048; rates other than 48 kHz expected to fail; more than one port at once. | Table of return codes. |
| P3 | Blocking behaviour: period and jitter of `sceAudioOutOutput`, queue depth, underrun behaviour, `GetLastOutputTime` resolution. | Timing log from 2,000 calls. |
| P4 | Mixing and lifecycle: mixed with system audio or exclusive? Behaviour when the app suspends or loses focus, and in rest mode. | Logged and heard. |
| P5 | `SCM_CREDS` (`cmsgcred`) on AF_UNIX at `/system_tmp`. This gates PA's SHM negotiation. | Creds arrive with uid. |
| P6 | Named `shm_open("/pulse-shm-N")` across two payloads; is `memfd_create` present? | Coherent mapping, or decide on patch 3. |
| P7 | TCP listen on `0.0.0.0:4713` from a payload; reachable from the LAN PC. | `nc` from the PC connects. |
| P8 | `dlopen` of a module `.so` stored under `/data` from a payload. | Symbol resolves and runs. |

If P1 fails in the background case, use the A.1 fallback (audio thread in the
compositor). Probe it inside the foreground app the same bounded way.

### A.4 Milestones

| ID | Deliverable | Acceptance |
|---|---|---|
| A0 | Probes P1–P8 | `probes/audio/RESULTS.md` with verdicts |
| A1 | PA + deps build for host and PS5 (`make pulse-ps5`) | Clean builds; host PA with null sink passes `pactl info` and `paplay` over unix and TCP |
| A2 | `module-ps5-sink` | On the console, `ps5wl-pulse.elf` plays a tone from the PC: `PULSE_SERVER=tcp:<ps5>:4713 paplay test.wav` audible, no underruns logged over 60 s |
| A3 | Local unix socket and a native client | `ps5wl-pacat` / tone client payload plays through `/system_tmp/pulse/native`; logs show SHM in use (or the documented copy fallback) |
| A4 | Lifecycle | The compositor autostarts the PA payload if it isn't already running (socket probe). PA survives app restarts. A clean stop path exists. Audio pauses or recovers across app suspend and rest mode per P4. |
| A5 | Docs | README and `docs/PS5-DEV-GUIDE.md` sections on audio. LKL instructions: `PULSE_SERVER=tcp:10.0.2.2:4713`. |

## Part B — GPU rendering

### B.1 Decisions

| Decision | Choice | Why |
|---|---|---|
| Renderer | **Patch wlroots 0.20.2's own Vulkan renderer** (about 600–800 lines in 5 files) instead of writing one. | It already handles transforms, blending, clipping, screencopy and shm textures (`render/vulkan/texture.c` L373, L815-822). What it lacks on PS5 is only interop: hard-required dma-buf/fd/modifier extensions (`vulkan.c` L463-484), DRM-fd-only construction (`renderer.c` L2593-2622), and dma-buf-only render targets (`renderer.c` L914-926, L2531). |
| Output path | **Render directly into the backend's VideoOut buffers** (option 2b). | RADV already forces `SW_64KB_R_X`, no DCC, for images created with `wsi_image_create_info{scanout=true}` (`radv_image.c` L1251-1255, L1789-1790). Import each registered buffer by host pointer, render, wait on the fence, `sceVideoOutSubmitFlip`. PS5_Vulkan shows RADV-written 1080p R_X buffers flipping (HARDWARE_FINDINGS 2026-09-27 and 2026-10-04). |
| Rejected | VK_KHR_display WSI on VideoOut (option 2a) | Compiled out of our Mesa on purpose (patch 0002). It would fight the backend's VideoOut ownership, is 4K-only at our pin, and would let plain payloads open VideoOut (safety rule 2). |
| Devices | **The renderer gets its own VkDevice**, separate from gpud's per-client devices. | vkr's per-context devices give device-lost isolation. On PS5 RADV, GPU VA equals CPU VA and host-pointer import works across devices (`radv_ps5_bo.c` L119-123, L167-198), so sharing is by address. |
| Venus zero-copy | **Private protocol `ps5wl_gpu_buffer_v1`** (gpu-server/PLAN.md G6): a client presents a gpud blob resource id. The compositor gets `{ptr, size}` from gpud with a reference count and imports it. | Removes the client copy and the compositor's staging copy. gpud must delay `munmap` while the compositor holds a reference: unmapping memory the GPU may sample is crash-class. |
| Fallbacks | pixman stays as a runtime fallback (`PS5WL_RENDERER=pixman`). Lavapipe stays a client fallback only. | Recovery path if the GPU renderer misbehaves. |

### B.2 Work items

1. **wlroots patch set** (`deps/ps5/patches/wlroots/`; build with `-Drenderers=vulkan`; needs native glslang in the container):
   - Make the dma-buf, fd and modifier extensions optional.
   - Add a constructor that takes a `VkInstance`/`VkPhysicalDevice` and needs no DRM fd.
   - Gate the format-modifier queries.
   - Add a host-memory render-target path: an image created over a host pointer with an optional scanout flag, plus a private buffer-capability bit shared with our allocator.
   - Skip the sync_file paths and use `QUEUE_FAMILY_IGNORED` for those buffers.
   - The renderer already waits for its command buffer on the CPU after submit (`renderer.c` L1047-1049), which keeps release semantics simple.
2. **Vulkan entry points in the compositor.** wlroots calls `vk*` directly, while gpud `dlopen`s `/data/ps5wl/libvulkan.so.1`. Use one scheme for both: a small generated trampoline, or `vkGetInstanceProcAddr` dispatch. Both must share one loaded RADV.
3. **PS5 backend:**
   - A custom `wlr_allocator` that hands out VideoOut buffers as `wlr_buffer`s.
   - Three registered buffers instead of two.
   - Memory type 12 (the type the WSI proved) instead of type 3.
   - Flip only after the render fence. Never write the buffer that is on screen.
   - Teardown order: renderer idle and destroyed → unregister and close VideoOut → free memory.
   - The CPU tile copy remains only for the pixman fallback.
4. **Format and attribute check:** our scanout attribute `0x8000000022000000` is proven for CPU-written buffers. For GPU-written buffers it is **[UNVERIFIED]**; the WSI uses `0x8000000000000000`.
5. **G6 zero-copy:**
   - gpud lookup/reference API.
   - Venus WSI buffer type that reports the blob resource id instead of copying.
   - Protocol plus `wlr_buffer_register_resource_interface`.
   - v1 acquire: the client CPU-waits its present fence (already the case on the CPU-image path).
   - v2 later: an acquire point via `wlr_surface_lock_pending`/`unlock_cached`, driven by gpud's retire callback.
6. **Client defaults:** `common/ps5wl-client` and the vkcube variants default to Venus (GPU). Lavapipe builds stay opt-in.

### B.3 Experiment ladder (strict order; stop at the first unexpected result; never provoke a GPU hang)

| # | Context | What | Risk |
|---|---|---|---|
| E0 | Host only | On the RADV PS5 host model, create the scanout image and fill it from a coordinate pattern with host image copy. Compare bytes with `compositor/src/backend/ps5/tiling.h` at all 2,073,600 pixels; check the footprint is ≤ 10 MiB. Separately, run the patched renderer on lavapipe with `PS5WL_NO_EXTERNAL_FD=true`, under ASan, with the headless backend and a fake host-memory allocator. | None |
| E1 | Foreground-app diagnostic, no VideoOut | Import a 10 MiB direct allocation (type 12, then type 3) as the scanout image. Clear and draw the pattern, 2 s fence, CPU read-back through `tile_offset`. | Low–moderate (C2b class) |
| E2 | VideoOut-only build | GPU-fill the registered buffers, flip, check a 9531 screenshot and a visual on the TV, then run the teardown order. | Moderate |
| E3 | Compositor with the Vulkan renderer, `PS5WL_TEST_SECONDS=60`, wl_shm demo | PNG, 59.94 Hz flips, CPU time per frame vs pixman, clean `LoadExec` exit. | Moderate |
| E4 | E3 plus Venus vkcube | Two RADV users in one process on one GPU queue. | Moderate |
| E5 | G6 | Venus client presents via `ps5wl_gpu_buffer_v1`. Kill it mid-frame to test reference-counted unmap. | Highest |

Each run follows the existing rules: bounded timer, kill clients before the
compositor's timer ends, `ps5ctl ps` before and after, keepalive running, stop
immediately if the console stops answering.

### B.4 Milestones

| ID | Deliverable | Acceptance |
|---|---|---|
| B0 | E0 host oracle + patched renderer on lavapipe | Byte-exact tile layout; host compositor + demo + Venus cube with the Vulkan renderer, ASan clean, screencopy correct |
| B1 | E1/E2 | GPU-written scanout matches the oracle on the console and on the TV |
| B2 | E3 | Installed app composites on the GPU by default. Demo and simple-shm look identical to pixman (PNG diff within tolerance). CPU per frame measurably lower. |
| B3 | E4 | Venus vkcube 600 frames with the GPU compositor, kill and relaunch, clean exit |
| B4 | E5 / G6 v1 | Venus vkcube presents without the client copy. Compositor and client CPU per frame logged. Kill mid-frame is safe. |
| B5 | Docs and defaults | README / guide updated; lavapipe documented as fallback only |

## Parallel work split (agents)

| Slice | Owner area | Can start | Depends on |
|---|---|---|---|
| Audio probes P1–P8 | `probes/audio/` | Now | Console time (serialized) |
| PA build + patches + host tests (A1) | `deps/pulseaudio/`, `audio/` | Now | — |
| `module-ps5-sink` + lifecycle (A2–A4) | `audio/`, compositor autostart hook | After P1/P3 | A1 |
| wlroots Vulkan patch set + host renderer tests (B0, part 1) | `deps/ps5/patches/wlroots/` | Now | — |
| Tile-layout oracle E0 + allocator/backend changes (B0, part 2; B1) | `compositor/src/backend/ps5/` | Now | — |
| Vulkan entry-point sharing (B.2 item 2) | `compositor/`, `gpu-server/` | Now | — |
| G6 zero-copy (B4) | `gpu-server/`, `deps/mesa/` Venus WSI, protocol | After B3 | B0–B3 |

One agent at a time owns the console. GPU experiments and audio probes take
turns; the GPU ladder has priority when both are ready.

## Open questions

1. Background `sceAudioOut` (P1). This decides where audio output lives.
2. SHM on the PA unix socket (P5/P6). If both fail, audio is copied through the socket: functional, slightly more CPU.
3. Scanout attribute for GPU-written buffers (B.2 item 4). Resolved at E2.
4. Host import of type-3 vs type-12 memory for the scanout images. Resolved at E1.
5. One shared GPU queue: heavy client GPU work can delay composition. Measured at E4; client throttling only if needed.
6. Does `sceAudioOut` need app focus or audio focus, and what happens across suspend/rest (P4)?
