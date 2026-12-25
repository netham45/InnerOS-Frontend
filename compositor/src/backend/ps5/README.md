# PS5 wlroots backend

`backend.c` implements wlroots 0.20 backend/output interfaces. It opens VideoOut
as SYSTEM (`0xff`), queries the current HDMI mode with
`sceVideoOutGetResolutionStatus`, and registers three type-12 direct-memory
scanouts of that size with `RegisterBuffers2`. This exposes the PS5's mode
(up to 3840×2160) in `PS5-TV-1` and in the guest's virtio-gpu connector.
If the firmware reports no usable dimensions, the compositor retains 1080p.
The mode is picked at startup; set the resolution in PS5 Settings before
starting InnerOS. `PS5WL_RENDERER=vulkan`
is the PS5 shipping default after the E0–E4 acceptance ladder: the patched
wlroots renderer writes directly into registered scanouts and CPU-waits its
render timeline before the backend submits the flip. The displayed buffer
stays locked until a replacement flip completes. `PS5WL_RENDERER=pixman`
explicitly selects linear buffers and the SDL 64KB_R_X damage tile copy as
a recovery path. elfldr has no environment: bake that recovery selection with
`env/run env PS5WL_RENDERER=pixman compositor/build.sh ps5`.
Scanout attribute `0x8000000022000000` passed GPU-written E2 pixel/flip checks,
but m3be's physical HDMI showed blue and red swapped relative to its debug
PNG (user's `badcolor.png` versus PS5 capture). The registered VideoOut format
expects R,G,B,X bytes; wlroots' little-endian XRGB8888 target writes B,G,R,X.
The backend now requests XBGR8888 for its Vulkan/pixman render target,
converts any CPU XRGB tile-copy source, and converts XBGR scanout words back
to canonical XRGB before encoding debug PNG. The physical fix needs a
subsequent console check; host pixel-word tests cover both directions.

Each scanout's tiled extent is rounded to a 2 MiB boundary: 10 MiB per buffer
at 1080p (30 MiB total), 32 MiB at 2160p (96 MiB total). Allocation searches
the full direct-memory pool, as in the PS5 RADV winsys and prospero-win, rather
than SDL's application-only
`AllocateMainDirectMemory` subrange. On firmware 10.60 a plain elfldr payload
returned `0x80020023` for SDL's 64 MiB main allocation, but the full-pool
20 MiB allocation, mapping and RegisterBuffers2 all returned zero. The optional
availability query returned `0x8002000c` despite the successful allocation and
is therefore diagnostic, not an allocation gate.

Idle hardware reflips also set wlroots' `output.frame_pending`. Completion
clears it through `wlr_output_send_frame`, preventing client damage from
scheduling an idle render while VideoOut already has a pending flip.

At start, after a VideoOut recovery and when a system event changed VideoOut's
answers, the backend asks for 119.88 Hz (`ps5_video_rate_ask` in `video_mode.h`).
VideoOut grants it only to a title whose `param.json` has `attribute3` 0x40. The
rate counts only when the measured refresh follows, and 2160p goes before it: a
display that has 120 Hz only at a lower resolution stays at 2160p and 59.94 Hz.
The output's mode tells the guest, whose display then lists both rates; a 60 Hz
guest mode doesn't switch the display, each of its frames is on for two refreshes.

The idle reflip is submitted late in an otherwise idle interval (the fixed
4 ms lead in `backend.c`), on a 120 Hz display at every second refresh. While guest scanout frames are arriving within two
VideoOut periods (at least two of a 60 Hz display), the idle watchdog defers the reflip and rechecks after one
period: an idle flip cannot occupy the hardware slot needed by the next guest
frame. If the guest stops, the watchdog restores regular hardware flips.
Zero-copy `done` is sent after the render pass releases its image, not after
the VideoOut flip. Independently, version 2 of `ps5_zc_scanout` reports the
VideoOut flip of every new frame to the core as an instant on the guest's clock,
a fixed lead early (`guest_clock.h`), and the guest's virtio-gpu vblank timer
follows it, so the guest paces its frames to the console's refresh. The guest
clock's origin is measured on this process's `CLOCK_MONOTONIC` from
`LKL_CTL_STATE` once a second: the core's clock is seconds away from it on the
PS5 and the guest clock drifts from both. The optional `flip_timing` log records the
submission offsets and whether flips reached the next vblank.

## Direct scanout

A zero-copy guest image that fills the screen is registered with VideoOut and
flipped itself, with no composite (`direct_scanout.h`). The image must be a
tiled GPU image in one piece of memory, 64 KiB aligned, of the display mode's
size or of a smaller 16:9 size VideoOut has buffers of (1080p to 2070p; the
display scales it). Everything else is composited: a prompt or other window
over the guest, a linear (dumb or Venus blob) image, a `wl_shm` surface.

The pointer is no reason to composite: the display thread draws it with the CPU
into the picture that is on screen, a guest image or a composite of ours
(`shown_pointer.h`), and puts back what it covered before that picture goes back
to its owner. Moving it takes no commit and no flip, so it can tear.

A frame that is
scanned out, or that replaces one, is reported done to the guest when its
flip completes. The log names the path whenever it changes
(`scanout path=direct`, `scanout path=composited reason=...`), and the flip
line counts frames per path.

The Vulkan entry-point trampolines and embedded gpud use one process-lifetime
RADV handle. Renderer and imported images are destroyed before VideoOut is
closed, then direct memory is unmapped/released before equeue deletion.
The byte-exact RADV host oracle and ordered hardware gate results are in
[`../../../GPU-RENDER-RESULTS.md`](../../../GPU-RENDER-RESULTS.md).

VideoOut requires the process's app ID to match the running foreground BigApp.
The earlier plain elfldr PID 147 submitted one flip before the console's system
actions stopped working; the user hard-rebooted it. The cause was not proven.
Do not run VideoOut through a background payload.

On firmware 10.60, foreground VIDEOOUT_ONLY PID 98 completed 899 flips in its
15-second validation window, measured 59.94 Hz, and completed backend teardown
before native app exit. PID 101 also completed 142 flips before
the shipping suspend-then-kill app lifecycle removed it. Full compositor
PIDs 109, 114 and 120 each completed a bounded 60-second run and clean teardown;
these runs prove native output/lifecycle, not successful client rendering or
physical input. Separate client rendering has its own acceptance requirement.

After the universal PS5 descriptor-compatibility cutover, foreground PID 132
imported separate clients 133 (`simple-shm`) and 134 (`demo`) at 1920x1080.
Surface commits reached 600/720; pixman compositions reached 1320. Actual
completed-scanout PNGs contain the animated color pattern and readable demo
text, not just the compositor's cursor. Evidence is under
`build/ps5/evidence/compositor-fd-fixed.log` and
`build/ps5/evidence/clients/{simple-shm,demo}.{log,png}`.
The same run resolved native mouse imports from
`/system/common/lib/libSceMouse.sprx`, returned zero from Init, and opened
merged mouse handle `0xc0700`. Physical keyboard/mouse/DualSense events remain
a separate human-interaction check. PID 132 completed 3541 flips and closed
VideoOut, deleted its equeue, unmapped and released direct memory; release
results were zero and its process disappeared after native app exit.

Final normal interactive installation was also exercised after console recovery:
installer PID 85 registered `PSWL00001` with result zero and installed the
no-timeout compositor plus a separate demo and demo-only autostart manifest.
The same HTTP handler used by the icon launched foreground compositor 87;
the compositor automatically started demo 88, which reached 3509 frames.
Logged client commits/compositions reached 3480 and VideoOut markers matched.
`build/ps5/evidence/final-demo.png` is the actual 1920x1080 completed scanout,
6,240,291 bytes, showing readable demo text/checkerboard and the software cursor.
The title-checked shipping helper 89 returned zero from SuspendApp, owned
SIGKILL and KillApp; the running BigApp became `0xffffffff`. The demo observed
Broken pipe after that forced close and exited with `failed=1`; this was not a
successful normal client exit. `final-processes.log` then showed only expected
resident installer 85 among ps5wl processes: compositor, demo, trigger and close
helper were absent. Files `final-{installer,compositor,demo,close}.log` under the
same evidence directory record the sequence. The app is installed but not
running; actual icon selection, HDMI visibility and physical input still need
the final human check. No fork or Vulkan client was used in this final preflight.

Vulkan tests must retain a foreground app context. On this console, otherwise
identical wrapped offscreen tests saw zero direct-memory pool size without a
BigApp, versus 12 GiB with compositor PID 142 active. In that live context,
test PID 143 exposed 11 memory types/two heaps and verified all 16,384 GPU-written
words. That is compute/readback proof, not successful Wayland presentation.

The separate native Wayland Vulkan client still has no successful presentation
proof. Its instrumented PID 191 reported a 12 GiB pool but
`AvailableDirectMemorySize(2 MiB)=0x8002000c` before loading Mesa; an actual
8,306,688-byte RADV allocation returned `0x80020023`. The foreground compositor
PID 190 instead reported the complete pool available and allocated/mapped its
20 MiB scanout with zero results. That run completed 3597 flips and clean
resource release, recorded in
`build/ps5/evidence/compositor-vulkan-uid-allocation.log`.
Do not turn a failed native allocation into an invented memory budget or claim
offscreen GPU readback as successful Wayland Vulkan rendering.

A coordinator-approved, isolated no-VideoOut BigApp fork diagnostic was then
stopped after the console became unreachable. The complete last log,
`build/ps5/evidence/bigapp-fork-budget.log`, is:

```text
[4432340 ms] ps5wl-fork-budget: fork BigApp parent pid=195 uid=0 euid=0 own_info_rc=0x0 own_app=0xe019 running_bigapp=0xe019
[4432342 ms] ps5wl-fork-budget: single fork returned child=196 errno=0
[4437342 ms] ps5wl-fork-budget: CHILD memory result missing bytes=0 expected=64
```

The child was to query native direct memory, allocate/map/release 8 MiB, report
through a pipe, and exit; the parent used nonblocking wait4 with a five-second
deadline. No child memory result, successful reap, or shell-exit result was
observed. Both the process-list request and prepared title-checked KillApp
helper launch failed with `[Errno 113] No route to host`; the helper was not
observed launching. Console loss followed the fork, but the failing syscall and
cause are unproven. All owned console actions/log pullers were stopped.
The temporary launcher source/build target was restored and the normal probe
rebuilt; resident installer 130 and its installed 60-second compositor were not
modified by this experiment. After recovery, the coordinator removed both
managed diagnostic uploads. The normal probe must be uploaded again before a
normal lifecycle check. Do not repeat the fork experiment automatically.

The exact SDL tile extent is 8,912,896 bytes. The native `tiling-bounds` test
enumerates all 2,073,600 scanout pixels, proves unique addresses, and measures
maximum byte end 8,830,976, below both SDL's extent and each 10 MiB allocation.
This rules out an ordinary out-of-bounds CPU tile write, not a VideoOut fault.

`safety.c` installs alternate-stack fatal handlers and an independent watchdog.
After one second without a main-loop heartbeat it logs the current main-loop
callback and its age once per stall; ordinary rendering closes VideoOut after
three seconds without a heartbeat or at the validation hard deadline. In-process
GPU-server startup instead has a bounded 30-second phase, and shutdown an
eight-second phase around its five-second drain; VideoOut activation clears
the startup deadline and restores ordinary heartbeat/validation monitoring.
Fatal text is sent without allocation or locks to stderr
and connected nonblocking log sockets. Normal teardown closes VideoOut, joins
the bounded waiter, unmaps/releases memory and deletes the equeue. Registration
ownership follows SDL_ps5video.c@ee4c47d's close-only contract; explicit
unregister of the currently displayed buffers is not required.
These are best-effort userspace safeguards, not recovery from a kernel deadlock.

## System events and VideoOut recovery (`sysevent.{h,c}`, `video_recover.{h,c}`)

When a guest's GPU work hangs, Sony's LncService kills SceShellUI about a second after it misses its heartbeat and
restarts it, while this foreground BigApp keeps running. The backend used to exit on the first failed `SubmitFlip`;
it now revalidates and re-establishes what the restart may have taken.

* **Events.** A thread (`sysevent.c`, 100 ms) polls `sceSystemServiceGetStatus` then drains `eventNum` events with
  `sceSystemServiceReceiveEvent`, as the God of War eboot does (`@0x54d019`, `@0x54d084`). Every event is logged raw
  (`sysevent event i/n type=0x… data=<32 bytes>`) and the status is logged whenever its leading bytes change
  (`eventNum`, `isSystemUiOverlaid` at +4, `isInBackgroundExecution` at +5), so a log of a restart shows what the
  console sends. The thread publishes a generation that rises on an event, a UI-flag change or a status failure.
* **Revalidation** (`system_tick`, 250 ms, dispatch thread). A new generation, or a submitted flip with no completion
  for 1.5 s, runs `ps5_video_check`: the foreground BigApp is still us, and `sceVideoOutGetFlipStatus` answers on the
  handle. A healthy display is left alone. A flip still pending after 3 s is re-opened even when the probe passes
  (at most 3 times without a completed flip in between).
* **Recovery** (`video_recover_tick`). A failed `SubmitFlip`, or a dead handle, sets `video_down`: no flip is submitted,
  a commit that finishes rendering keeps its flip pending, and recovery closes the old handle, opens a new one,
  re-attaches the existing equeue (`AddFlipEvent`), sets the flip rate and re-registers the existing buffers. The
  direct memory, the buffers and the equeue outlive the handle, so the flip thread never restarts. The pending flip is
  resubmitted on the new handle; with nothing pending the idle flips and frame clock restart. If another BigApp owns
  the foreground, or ownership cannot be read, recovery waits (it is not a failure; an unreadable ownership is waited
  out for 30 s, then attempted). A changed display mode cannot reuse the registered buffers and fails the attempt. The
  process exits through `ps5_process_exit` only after 5 consecutive failed attempts, counting a recovered handle that
  fails its first submit; a completed flip clears the streak.
* **Input.** The revalidation requests `ps5_input_revalidate`: the foreground profile is re-read at once (it was read
  at start only), discovery runs off its 5 s cadence, and after a recovery or a profile change the keyboard and mouse
  handles are reopened. A pad handle is not closed (that is a guest-visible unplug); one that fails a read closes and
  reopens itself, and a keyboard or mouse handle failing 250 consecutive reads does the same.
* **Audio** keeps its own retry (`audio/module-ps5-sink.c`: a failed `sceAudioOutOutput` closes the port and reopens
  it once a second).

Host tests: `sysevent-test` (scripted status/events, cap, failures, polling thread), `video-recover-test` (the policy
against a mock SDK), and `input-path-host.sh` (`test_input_revalidate`). What a restart really sends is unknown until
the first log; the receiver exists to find out.
Owned foreground applications terminate through shipping SDL's
`sceSystemServiceLoadExec("exit", NULL)`, not raw `_exit`: PS5_RetroArch's native
entry point documents raw kernel exit raising SIGSYS. SIGSYS is also contained
and logged. If LoadExec returns, its result is logged and the process waits for
app-manager termination instead of executing the forbidden raw BigApp exit.

Bounded diagnostic builds additionally include `fault.c`, adapted from the
Vulkan client collector: module maps, all GPRs, RIP bytes, stack words and a
bounded frame chain are collected by a separate thread. Native signal context
uses the firmware-measured64-byte prefix from `probes/lkl/faults.c`.
SIGPIPE is contained as a fatal error too, not ignored. STOP and EXIT markers
use the emergency writer so immediate app-manager exit cannot discard them.

Regular builds link `ps5wl-gpud` and start it before backend initialization and
Wayland socket creation, with PS5 defaults of 128 MiB host memory per context
and 64 contexts. The compositor selects its own Vulkan renderer independently;
GPU-server startup failure is logged without disabling ordinary Wayland rendering.
For a PS5 desktop session, `PS5WL_GPU_VIRGL=1` explicitly requires hardware virgl:
after native VideoOut and PulseAudio startup, the compositor checks the
GPU/virgl preflight and prepares one bounded direct-memory staging pool on
the main thread before creating the session or starting attach/donation/BOOT.
Preflight or pool failure refuses guest BOOT through native teardown; without
this opt-in, ordinary startup behavior is unchanged. Gpud owns the pool and
releases it only after successful GPU-worker/renderer drain at shutdown;
`-EBUSY` retains the mapping and skips live GPU/VideoOut teardown before native
app exit. The isolated `VIDEOOUT_ONLY` path excludes the GPU server entirely.
These integration paths require the console acceptance gates in
`gpu-server/PLAN.md`; the installed normal preflight image described above
predates this integration.

The later approved C-series established the host-memory prerequisites without
deploying this integrated compositor. Native C1 measured about 409 MiB flexible
headroom; 64/256 MiB shared mappings succeeded and 1 GiB returned `ENOMEM`, the
plan's expected quota gate. The authorized continuation completed released
2–256 MiB full/main direct-memory ladders, `SOCK_SEQPACKET`, RADV `dlopen` and
`vkCreateInstance`. C2a then GPU-filled shared mappings of 16 KiB, 8 MiB and
64 MiB while normal compositor 102 was foreground; a second payload received
each fd and verified every word with zero mismatches. Native no-VideoOut C2b
115 created a RADV device, cleared a 64×64 R32_UINT image, copied to imported
16 KiB SHM and verified all 4096 words with zero mismatches. Every two-second
fence wait returned success. Logs are `build/ps5/gpu-probes/c1-remaining.log`,
`c2a-{16384,8388608,67108864}.log` and `c2b.log`; the probe owner's
`gpu-server/probes/RESULTS.md` records full measurements. The final process
snapshot `build/ps5/evidence/c-series-final-processes.log` contains only resident
installer 85 among project processes. These results do not yet prove Venus
protocol clients or Vulkan Wayland presentation through the integrated server.

Wayland library diagnostics are routed to the same TCP logger as wlroots, so
protocol failures remain observable without payload stderr forwarding.
The payload callback honors wlroots' configured verbosity. Finite validation
builds log every flip timestamp; normal interactive builds retain the first and
every-120th completion/status sample without filling the ring with per-flip
or wlroots debug messages.

A thread blocks in the Sce flip equeue with a bounded shutdown timeout and
writes completion timestamps to a pipe watched by the Wayland event loop.
Only that event-loop thread sends wlroots present/frame events. Unchanged scenes
re-flip the existing buffer, keeping the flip clock alive without rendering or
copying. Backend teardown joins the thread, removes fd/timer sources, closes
input/VideoOut/equeue and releases mapped/direct memory.

`input.c` maps USB HID usages to evdev keys and reports relative mouse and
DualSense events through wlroots keyboard/pointer interfaces. The compositor
builds a link-only `libSceMouse.so` with SONAME `libSceMouse.sprx`, using the
SDK's `sce_stubs` format. SDK `crt/rtld_sprx.c` loads the real console module
and resolves Init/Open/Read/Close by NID; no mouse implementation is embedded
in the import library. This replaces the unsuccessful sysmodule/plain-dlsym
path. The ABI declarations follow upstream SDL and prospero-win. Actual module
import readiness, initialization results, device handles and real events are
logged, not inferred from device enumeration.
The SDK reader samples at up to 250 Hz and publishes a coalesced snapshot with
a one-byte fd wake. The Wayland thread handles it without a second polling
timer, and takes any already-published snapshot before building an output
frame. The reader never holds the publication lock while calling the SDK,
and the loop releases it before routing input. The reader, Wayland dispatch,
render and flip waiters log their Sony scheduling class/priority at startup.
A recognized Sony RT thread at a priority worse than 705 moves to RR/705
and logs readback. Priority 700 is unchanged; RR/705 is behind the Sony
service band at 700 and ahead of the guest band at 711 and worse. The waiters
block between work; the compositor does not add a busy loop or change CPU
affinity.

`capture.c` serves a raw PNG on TCP 9531 when a host connects. It reads the
completed tiled scanout back into RGB, not a pre-composition client buffer.
This proves the pixels submitted to VideoOut; it does **not** capture the PS5
system overlay. The SDK has no ScreenShot/Capture library stubs, and the
public cursor exports lack a verified PS5 argument ABI, so capture uses our
own readable direct memory and cursors use wlroots' built-in software fallback.
The debug encoder uses bounded per-row storage and stored DEFLATE blocks.
The native `capture-png` Meson test drives the real capture socket and verifies
PNG chunk CRCs, DEFLATE/Adler32, dimensions and every RGB pixel of an image.
Capture runs synchronously in the Wayland loop; a diagnostic pull can briefly
delay frame/input processing. It is not a continuous recording interface.
The backend's always-on `gpu-flight` recorder keeps 256 output commits,
render-wait outcomes, flips and idle re-flips in memory. It samples 64 sites
in the already mapped scanout per completed/idle flip, without GPU readback
or per-frame logging. A changed sample on the same buffer with no intervening
output commit, a failed render wait, or a one-frame impulse at eight or more
sites with otherwise stable neighbours dumps the ring and 32 subsequent events
to the compositor log. These are diagnostic triggers, not a proof of cause;
stable samples cannot prove an actively rendered guest frame was correct.

`display_pipe` (meson `-Ddisplay_pipe=true`, define `PS5WL_DISPLAY_PIPE`, default off, nothing compiled in when off)
measures the compositor's share of the guest present -> done -> flip pipeline on `CLOCK_MONOTONIC`, the clock of the core's
`gpu_now_ns`, so its lines join the core's `ps5: gpipe f id=<seq>` lines (`td` = the compositor clock in us when `done` was
queued; the core's `t_done_us` is its own handling time of the same event). `display_pipe.{h,c}` keep static state (no
allocation, no printing on the hot path), hooks run on the main loop thread (the flip thread's stamp travels in the flip
pipe), and a 15 s loop timer prints the `display-pipe` families: `loop` (dispatch iterations, longest `output_frame`, frame
events and composed frames by kind, composed/idle flips), `zc` (presents/dones by 3D/dumb, superseded/failed/dropped),
`zc-stage` / `zc-flip` (log2-us histograms, `p50<N` is a bucket upper bound, `max` is exact: recv->frame event, event->render
start, render, render end->done, recv->done, done->flip, flip stamp->main-thread handled, render CPU time and
`render_wait_est` = wall - thread CPU of `wlr_scene_output_build_state`), `flip-lag` (all flips), `shm` / `shm-flip` (the
wl_shm route, keyed by a local counter), `cursor` / `cursor-legs` (guest virtual-pointer motion -> render start -> commit ->
flip complete, motions coalesced per frame), `cb` (longest single main-loop callback per watchdog phase name) and `ring`
(the last 32 frames: `[seq kind event td rf er rn rd tot df fh]` in us, kind 3 = 3D, 0 = dumb, 2 = shm; event F =
flip_ready, I = idle callback, S = first frame, - = committed outside `output_frame`). Limits: the CPU wait of the render
timeline used to be inside wlroots' Vulkan pass submit (estimated as wall - thread CPU); the render is now submitted without a
wait and `render` ends at the submit, so `render_wait_est` is ~0 and the GPU time is in `render end->done` (`done` is sent
when the render completes). The shm upload
(`write_pixels` memcpy) happens inside wlroots' surface commit and cannot be bracketed from this directory, so the shm `recv`
stamp is taken after it (the xdg commit listener). Proof: `compositor/tests/display-pipe-host.py`.

The guest core's scanout is an image-only `ps5_zc_scanout` surface: the
Wayland presenter no longer allocates or attaches fullscreen `wl_shm`
buffers. VirGL images and dumb guest-page windows keep their existing
ticket path; Venus HOST3D blob views additionally carry their validated
SHM backing, format, stride and crop offset in gpud's pinned ticket.
The compositor imports that window as a linear sampled Vulkan image,
using an explicit linear modifier layout for a nonzero offset. If gpud
or the GPU refuses the exact layout, the image fails; no SHM texture
upload or pixel repacking can display an obsolete frame. The guest
toplevel and input focus remain intact while its image node renders.

## Render completion (`render_wait.{h,c}`)

A commit's host-memory render is submitted by `output_frame` without a CPU wait (wlroots patch 0005). The backend hands the
timeline point to one worker thread (`render_wait.c`, bounded 2 s wait, sleeps in `vkWaitSemaphores`), which reports through a
pipe; `render_ready()` on the dispatch thread then submits the VideoOut flip and calls the render-done report
(`ps5_backend_set_render`): the zero-copy `done` (`ps5_zc_scanout_render_complete`, the guest may rewrite the image only then),
then the frame callbacks (`server_render_done`). A scanout image destroyed while the render is in flight is released when it
completes. CPU-rendered (pixman) frames post their completion through the same pipe. The dispatch thread (Wayland requests,
input timer, flip pipe, watchdog heartbeat) no longer sleeps for the GPU. Proof: `compositor/tests/render-wait-host.py`.


Sources:
- https://github.com/ps5-payload-dev/SDL/tree/release-2.30.x-ps5/src/video/ps5
- https://github.com/ps5-payload-dev/SDL/tree/release-2.30.x-ps5/src/joystick/ps5
- https://github.com/mpereiraesaa/prospero-win/blob/main/native/pw_hid_ps5.h
- https://github.com/ps5-payload-dev/elfldr/blob/master/socksrv.c
- https://github.com/ps5-payload-dev/sdk/blob/master/sce_stubs/Makefile
- https://github.com/ps5-payload-dev/sdk/blob/master/sce_stubs/genstub.py
- https://github.com/ps5-payload-dev/sdk/blob/master/crt/rtld_sprx.c

The tile implementation is altered from SDL; its license is in `LICENSE.SDL`.
GPU rendering is a client capability, not a claim about this pixman compositor.
Build/link success alone is not evidence of hardware output or input.
