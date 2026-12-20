# ps5wl

`ps5wl` starts from `tinywl/tinywl.c` in the locked wlroots 0.20.2 release.
The upstream MIT license and attribution are preserved in `LICENSE`. The source
retains tinywl's scene graph, xdg-shell, seat, input and move/resize handling.
Super+Tab cycles compositor windows; Alt+F1/Alt+Tab cycle too, except
while the Linux guest's display surface has focus (they then belong to the guest).
Alt+Escape, Super+Escape, Ctrl+Alt+Backspace and DualSense Options+Share ask to quit
(see "Guest session and Quit" below).

All builds enter the Ubuntu 26.04 LTS rootless build container through `env/run`.
Compiler tools, development libraries, scanner and XKB data from the workstation
are not used.

```sh
make deps-host
make compositor-host
compositor/tests/smoke.sh
```

The host executable is `build/host/compositor/ps5wl`; its runtime library search
path points to the pinned host sysroot. Run it in the container (the executable
is linked for the container's libc, not the Ubuntu host's):

```sh
# Use a private mode-0700 runtime directory under the mounted repository.
mkdir -p build/host/runtime && chmod 700 build/host/runtime
env/run env XDG_RUNTIME_DIR="$PWD/build/host/runtime" build/host/compositor/ps5wl -b headless
# To nest, the parent socket must be accessible inside the same repo mount:
env/run env XDG_RUNTIME_DIR="$PWD/build/host/runtime" WAYLAND_DISPLAY=wayland-0 \
  build/host/compositor/ps5wl -b wayland
```

`-b headless|wayland` overrides `PS5WL_BACKEND`, then `WLR_BACKENDS`; the default
is headless. Only those two backends are accepted. Pixman is the default renderer.
`-d name` sets the listening Wayland socket name; otherwise libwayland selects an
available `wayland-N` socket. `-s command` runs a startup command with the selected
`WAYLAND_DISPLAY`. Nested mode connects to the incoming `WAYLAND_DISPLAY` before
replacing it with the compositor's listening socket for child clients.

The smoke script creates a private runtime directory under `build/host`, starts
the headless compositor for three seconds and connects the in-tree
`registry-dump` client, linked against the same pinned libwayland. It lists all
globals and fails unless `wl_shm`, `xdg_wm_base` and `wl_compositor` are present;
then it requests graceful SIGTERM shutdown. Neither `wayland-info` nor any system
Wayland client is needed.

PulseAudio 17.0 is statically embedded in this process on host and PS5. Host
output is a null sink named `ps5`; the unix socket follows PA's normal runtime
path (`PULSE_RUNTIME_PATH/native` when set), and TCP listens on `0.0.0.0:4713`.
`make compositor-host` builds the PA dependency first. Only one host compositor
should own port 4713. Audio startup never blocks Wayland; stop is bounded to
approximately 500 ms, including a stuck platform call. See
[`../deps/pulseaudio/README.md`](../deps/pulseaudio/README.md) for real-client,
ASan/UBSan and active-stream teardown checks.

The PNG readback encoder has a separate host regression test:
`env/run meson test -C build/host/compositor capture-png --print-errorlogs`.


```sh
make gpud-ps5       # pulls SDK, host tools, pinned Vulkan headers, PS5 deps, Mesa and gpud
make compositor-ps5 # builds the PS5 app with the matching GPU server
```

The PS5 build requires `build/ps5/sysroot/lib/pkgconfig/wlroots-0.20.pc`,
`build/ps5/sysroot/lib/pkgconfig/ps5wl-gpud.pc` and `build/ps5/cross.ini`.
The dependency build produces wlroots/cross configuration; the GPU-server build
installs the in-process GPU daemon archive and package metadata.
The pinned runtime Vulkan driver is `build/ps5/sysroot/lib/libvulkan.so.1`;
the GPU server loads it lazily from `/data/ps5wl/libvulkan.so.1` on the console.
Regular builds also import the SDK's `SceAgc` and `SceAgcDriver` modules, matching
the native GPU probes; the isolated VideoOut build does not add those imports.
The PS5 build uses the SDK prospero compiler/cross configuration and static
dependency linking, producing
`build/ps5/compositor/ps5wl`. Missing dependencies fail with the required next
command, not by falling back to host packages. PS5 selects the custom VideoOut
backend automatically, logs on TCP 9530, and listens on `/system_tmp/wayland-0`.
The PS5 compiler is the repository compatibility proxy. Changes to the cross
configuration, proxy, public-loader binding list or injected runtime archive
wipe Meson's cached compiler identity before rebuilding; incremental reconfigure cannot retain an old SDK
compiler that bypasses the PS5 descriptor compatibility layer.
The pinned evdev/pc105/us XKB keymap is compiled on the build host and embedded;
no console XKB files or shell are required. New PS5 windows are maximized to
the PS5's current output resolution, detected when InnerOS starts.
Keyboard/mouse and DualSense poll at 250 Hz. The PS5 guest sees
the DualSense as separate standard virtio-input gamepad and two-slot multitouch
touchpad (`BTN_TOUCH`, tool count, buttonpad click); Linux libinput supplies
tap-to-click and two-finger scrolling. Sticks, Cross and triggers are **not**
mouse actions. In a standalone compositor without a guest, only the
touchpad's movement/physical press provide a pointer fallback.
Ctrl+Alt+Backspace or Options+Create (Share) asks to quit; with the
prompt open Cross confirms and Circle cancels. The physical keyboard's raw
USB HID usages and modifier bits are logged on transitions to diagnose VT
SysRq key translations without remapping the stock guest keymap.

**Input latency.** The input thread (`comp-input`) polls the SDK every 4 ms on an absolute schedule, at real-time priority
(`ps5_rt_thread_priority`: Sony FIFO 680, the core's real-time level; the first of 680 / 690 / 699 the kernel grants, logged as
`rt sched input: ...`), and while the guest's window is focused and no compositor prompt is up it posts the guest's keyboard, mouse,
DualSense and rumble straight to the core's virtio-input devices (`backend/ps5/guest_lane.c`, `LKL_BRIDGE_A_INPUT`, one ctl call per
frame) from that thread: no compositor loop (it renders, flips and drains gpud) and no Wayland connection into the core's single GPU
worker sit in the path. The compositor loop only publishes who owns the input (`ps5_input_set_route`, on focus / prompt / session /
toplevel changes and every 100 ms) and the lane releases a device's keys, buttons and sticks in the guest in the same critical section
that takes it away. Compositor chords taken from the guest keyboard (Ctrl+Alt+Backspace, Alt/Logo+Esc, Logo+Tab/F1) are handed to the
loop (`ps5_input_hooks.key_action`) and never reach the guest. A poll with nothing for the compositor loop no longer wakes it.
Every 10 s window that carried input logs `input latency 10s: ... us(p50/p99/max) wake= sdk= lane= post= loop=`: `wake` is the thread
waking late against its deadline (CPU starvation / priority), `sdk` one poll's Sony calls, `lane` the whole guest hand-off of a poll,
`post` one ctl call into the core, `loop` the compositor-bound residue waiting for the compositor loop (a stalled loop shows here and
no longer matters for the guest). The core's side (post -> guest interrupt handled) is `ps5: mw irq.ack.input`.

Regular PS5 builds start the in-process GPU server before creating the VideoOut
backend or Wayland socket. It uses the GPU-server defaults (128 MiB of host
memory per context, at most two contexts); the PS5 compositor selects the
process-shared native RADV Vulkan renderer by default (`-Dps5_renderer=vulkan`).
Shutdown drains the GPU server for up to five seconds before backend teardown.
A busy drain retains GPU mappings until native application exit. GPU startup
and shutdown have bounded 30-second/eight-second watchdog phases; arming
VideoOut restores the ordinary three-second heartbeat. The isolated
`PS5WL_VIDEOOUT_ONLY=true` build does not link or start the GPU server.
The input-free native-RADV B17 results below prove dma-buf pixels and feedback,
not an entire stock Linux guest/game path (see `../gpu-server/PLAN.md`).

For unattended hardware validation, build with
`PS5WL_TEST_SECONDS=60 make compositor-ps5` (accepted range 0–90, default 0).
This timer requests full teardown and then process exit, including when running
inside a signed foreground launcher. Normal interactive builds leave it off.
VideoOut requires the foreground BigApp launcher; the backend rejects a plain
background elfldr process before opening VideoOut. First validate the isolated
output with `PS5WL_VIDEOOUT_ONLY=true PS5WL_TEST_SECONDS=15 make compositor-ps5`
and launch that artifact through the foreground launcher without rebuilding it.
Do not use `ps5ctl run` directly for the compositor.

TCP 9531 returns a raw PNG of the completed, de-tiled scanout on connection;
use `tools/ps5ctl screenshot --port 9531 --output capture.png` to pull it.
System UI overlays are not included in this readback.
Surface-commit counters include the xdg app ID and title, so simultaneously
running demo and Vulkan windows can be distinguished when comparing client
present counts with compositor commits.


The home-screen launcher bundle installs the separate interactive demo at
`/data/ps5wl/bin/ps5wl-demo.elf` and writes a demo-only autostart manifest.
See `../launcher/README.md` for the final build/install command. Demo-only
startup avoids focus ambiguity during the keyboard/mouse/controller check.

`/data/ps5wl/autostart.txt`, when readable, contains one absolute client ELF path
per line (`#` comments allowed). Only `ps5wl-*` payload paths are sent as
`file://...?pipe=0` requests to the loopback elfldr on 9021. This does not change
Payload Manager autoload/configuration. To add other clients manually, upload
them through `tools/ps5ctl` and use its returned console paths in this list;
reinstalling the launcher restores its bundled demo-only manifest. Install and
start the compositor itself through the foreground launcher, not a background
payload upload.

Host builds also expose screencopy and virtual keyboard/pointer protocols for
the pinned client integration tests. These injection protocols are not exposed
on the console. See `src/backend/ps5/README.md` for backend design and hardware
validation boundaries.

## Native idle-power prevention

With `PS5WL_POWER=true` (the default), the PS5 backend calls
`sceSystemServicePowerTick()` for each dispatched key/motion/button/scroll event.
It also calls PowerTick at startup and every ten seconds, including with no
client activity. Startup/periodic logs on TCP 9530 include the native cached
remaining seconds before/after the tick and its return code. The compositor
never calls the private `sceShellCoreUtilResetAutoPowerDownTimer()` API.
The backend owns and removes its timer during teardown; it does not change
system Settings.

For the approved power-disabled bisect, build with
`env/run env PS5WL_TEST_SECONDS=60 PS5WL_POWER=false compositor/build.sh ps5`.
This maps to Meson `-Dpower=false`: the native power module is omitted, all
input/startup/getter calls are compiled out, and no power timer is created.
This switch does not control a separately running background keepalive.

The call pattern follows [PS4 Cast's idle-lobby fix, commit 1057d0674765](
https://github.com/darkwitchblade/ps4-cast/commit/1057d0674765295a48b1da8188a526aa8ddf80d7)
(PowerTick every frame), and [TokenStation5's ten-second PS5 loop, f4b2af4b9fc4](
https://github.com/ThatRetiredDude/TokenStation5/commit/f4b2af4b9fc4c677199032f64d27ac21a7271cdc).
Those are upstream implementation evidence, not hardware validation of ps5wl.
The private query/reset no-argument ABI was separately verified on firmware
10.60 by read-only SDK `mdbg_copyout` of the native functions:
`build/ps5/evidence/power-abi.log`. The getter returns seconds directly, not
through an output pointer; raw `65535` means absent/invalid cached state.
Immediate before/after values may match because the getter reads shared state;
subsequent periodic samples show whether the shell actually refreshed it.

For a development session outside the foreground app, build and launch the
separate background helper:

```sh
env/run bash compositor/tools/build.sh
tools/ps5ctl run build/ps5/keepalive/ps5wl-keepalive.elf
tools/ps5ctl logs --port 9539
```

The helper calls PowerTick plus the private auto-power-down timer reset at
startup and every 30 seconds, logging its PID and remaining-seconds/return-code
evidence. It has no VideoOut/GPU work, app spawning,
Settings edits or autoload changes. Leave it running only for the authorized
development session; stop its receipt-owned PID with `tools/ps5ctl kill PID`.
If the SDK reports the generic `payload.elf` process name, that command's name
guard refuses it: use `tools/ps5ctl kill PID --force` only after matching the
exact PID to this helper's TCP 9539 startup log and upload receipt. Never use
the override for a system or otherwise unidentified process.
Stopping a host log observer does not stop the helper.

Firmware 10.60 bounded background verification observed PID 88 (uid 1) through
65 seconds, with startup and two 30-second refreshes. Every PowerTick/reset
return code was zero, and cached remaining seconds were `0` before and after
each refresh. Evidence is `build/ps5/evidence/keepalive.log` and
`keepalive-final-processes.log`. The session helper was left running as requested.
These samples establish successful calls and residency, not a positive countdown
being reset or prevention through the console's full auto-rest timeout.


## Renderer loss

The Linux guest lives and dies with this process, and until now a lost Vulkan device ended it: a queue submit that answered `VK_ERROR_DEVICE_LOST` made the scene build fail,
`output_frame` logged `STOP Vulkan scene build failed; preserving GPU mappings` and exited 2 (the pf183 chain: a guest context's failed sparse bind, the compositor's next submit lost, every
Linux process gone). wlroots' Vulkan renderer already announces the loss (`renderer->events.lost`, `render/vulkan/pass.c`); `ps5wl.c` now listens (`server_renderer_lost`) and, from a timer
on the event loop, replaces the renderer the way sway and kwin do after a GPU reset (`server_renderer_replace`):

- a new `wlr_renderer` on the same `VkInstance` (a new `VkDevice`) and a new allocator, handed to the `wlr_compositor` global, to every output (`wlr_output_init_render`: a new
  swapchain, so VideoOut's registered buffers are imported again by the new device), and on the console to the backend (`ps5_backend_set_render`) and the zero-copy scanout
  (`ps5_zc_scanout_set_renderer`: every live guest image is imported again);
- the scene's own buffers, the cursor and the clients' client buffers drop their textures of the old renderer when it announces its destruction; a client's surface gets a new texture from
  its **next commit**. A client that is idle at the moment of the loss shows nothing until it commits again (the guest's display does not depend on it: its frames are scanout images);
- the whole scene is damaged and a frame scheduled. While the replacement is pending nothing renders and a failed frame is not an error (`renderer_recovering`);
- at most three recoveries per minute; the next loss is an unrecoverable one (below), so a device that is lost again at once does not spin.

**Unrecoverable loss** (`server_gpu_dead`: the process's queue is lost for good, no new renderer could be made, the budget is spent, or any other failed frame): nothing renders from then on and
the guest is **not killed**. It gets its power button (`server_quit`, as the Quit prompt does) so it syncs its disks and stops its services; when it ends, `session_done` leaves the compositor
through the normal teardown, which keeps the GPU mappings when the drain is refused (exit 1). A guest that has not stopped after `GPU_DEAD_SHUTDOWN_MS` (30 s) gets Force off (HALT), and after
`GPU_DEAD_FORCE_MS` (30 s) more the process ends as the failed frame always did (`STOP ..., exit 2`). Not run on the console: the host has no session, so only the no-session path (the compositor ends) is tested.

Console only: the old renderer is never destroyed (its imports of VideoOut buffers and guest memory may still be read by the lost device's work; textures that refer to it are detached through its
destroy signal instead, the device and the imports stay until the process ends), and the replacement waits until the backend has been told the lost device's in-flight render failed (the
waiter's 2 s bound; `RENDERER_RECOVER_SETTLE_MS`). The process's RADV queue is shared by every device in it. When it is lost too (the 10 s stall check, a refused AGC submission) a new device would be lost on its first
submit, so the recovery asks the winsys to recover the queue first (`ps5wl_radv_queue_recover`, Mesa 0142: a new ring and marker, the devices with unfinished work lost, a probe through AGC that must land; the winsys
also tries on its own after 1 s). If it cannot (an older winsys without the export, the kill switch `PS5WL_RADV_QUEUE_RECOVERY=0`, a probe that does not land, three recoveries already) the guest is shut down gracefully. The
host stand-ins are `PS5WL_TEST_QUEUE_LOST` and `PS5WL_TEST_QUEUE_RECOVER`. **Untested on the console.**

Host test: `env/run compositor/tests/renderer-lost.sh`. `tests/renderer-lost.c` includes the real `ps5wl.c` (headless backend, host-memory Vulkan renderer over lavapipe, the wl_shm demo
client, screencopy); `tests/renderer-lost-vk.c` (`LD_PRELOAD`) makes the first `VkDevice` answer `VK_ERROR_DEVICE_LOST` after N submissions and leaves the next ones alone. Scenarios: *control*
(no loss), *recover* (device 1 lost after 40 submissions: new renderer, the client finishes 500 frames with `failed=0`, a screencopy taken after the loss shows the demo, device 2 carries the
frames with none refused, clean exit), *recover-keep* (the lost renderer detached and kept), *budget* (every device lost: three recoveries, then the graceful shutdown), *queue-lost* (the queue is lost and cannot be recovered: graceful shutdown), *queue-recovered* (the winsys recovers the queue: the renderer is replaced and the client finishes) and *quit-lost* (a quit with a lost queue ends by itself).


## Guest session and Quit

The Linux guest lives and dies with this process (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 6.2), so Alt+Escape,
Super+Escape, Ctrl+Alt+Backspace and DualSense Options+Share open a modal Quit prompt. For a guest,
Enter, `y` or Cross selects **Shut down** (send the virtual power button once and let the guest's
own desktop policy decide); `f` or Square selects **Force off** (HALT now). Escape, `n`, BackSpace
or Circle cancels the prompt. All other keys are swallowed. When the guest is still running after
Shut down, reopen the same prompt with any Quit shortcut: **Force off remains available**, while
Enter/Cross cannot send another power key or force HALT. The guest's desktop dialog is not bypassed:
cancel the compositor prompt to choose its power-off action in the guest, keep waiting, or explicitly select Force off.
While the prompt is up it owns the pointer (no client keeps pointer focus, a pointer lock/confine or a move/resize;
the guest's held mouse buttons are released). Shut down, Force off and Cancel all hand the pointer back through one
path: to the guest while it is still alive (RUNNING or waiting after the power button, so its shutdown dialog stays
clickable) or else to the surface under the cursor.

There is no automatic 60-second shutdown timeout. When the guest stops itself, the compositor
HALTs the stopped core, returns donated RAM, DETACHes and exits; a guest that remains at a dialog
can remain there indefinitely. SIGINT/SIGTERM request Shut down without a prompt, even if repeated;
SIGUSR1 explicitly forces HALT. Force off still preserves the core's HALT safety/retry rules and
never releases live donated RAM. Without a guest the prompt asks about exiting the compositor.

After the core stops and Wayland dispatch ends, the PS5 frontend waits at most two seconds for
its native Vulkan queue to drain before destroying renderer resources. On failure it leaves
the live GPU and VideoOut mappings to BigApp exit instead of entering the renderer's idle waits.

Key routing is `src/keyroute.c` (pure, table-tested). Alt+F1/Alt+Tab pass to the focused client when it is the guest's
display surface (`PS5WL_CORE_APP_ID`, default `org.lkl.display`, set by core/dev/dev_gpu_wl.c); with fewer than two
toplevels nothing is swallowed.

When the guest owns the pointer (PS5 session), the PS5 mouse is the guest's own relative pointer, exactly like the DualSense
touchpad is its touchpad: raw device counts, buttons and wheel go to the core's virtio mouse (`LKL_INPUT_MOUSE`, EV_REL /
EV_KEY, `src/guest_mouse.c`, host-tested in `tests/guest_mouse.c`) through `ps5wl_session_post_input`; the guest's libinput
applies the acceleration. Nothing is sent as `wl_pointer` motion/button/axis to the guest toplevel any more, and the compositor
keeps no pointer position of its own for the guest: the **visible** cursor is only the guest's `MOVE_CURSOR`, which returns over
a separate virtual-pointer connection. (The old model, summed deltas accumulated in `guest_input` and sent as absolute tablet
positions with the visible cursor predicted locally and `MOVE_CURSOR` echoes filtered by `guest_cursor_follow.h`, made the guest
and the compositor both integrate the same motion; it remains only in the non-PS5 host fixtures.) A button still down when the
pointer leaves the guest (focus change, quit prompt) is released in the guest on the next pointer event. The wheel is sent as
`REL_WHEEL_HI_RES` (120 per notch) plus whole-notch `REL_WHEEL`, vertical sign inverted for evdev.

The ops that talk to the core are a table (`src/session.h`):
- PS5, `-Dsession=true -Dloader_src_dir=... -Dcore_abi_dir=... -Dsession_boot_c=...`: `src/session_ps5.c`
  (loader `ml_attach` + `syscall 210`). The BOOT recipe is `ps5/app/ps5wl_boot_core.c` from the lkl-kernel tree;
  it requires `core:2:prepare` and `/data/lkl/root.img`. Native socket defaults are
  gpud vtest `/system_tmp/ps5wl-gpu-0`, PulseAudio `/system_tmp/pulse/native`
  and Wayland `/system_tmp/wayland-0`; PS5WL_GPU_DIR, PS5WL_SND_DIR and
  PS5WL_WL_DIR override the directories separately. Legacy PS5WL_SOCK_DIR
  selects the old common-directory layout for host fixtures, not native
  acceptance.
  Guest TCP and UDP listeners bind the same port on the PS5. A conflicting
  native bind fails in the guest; it is never moved to another port. On a trusted
  LAN, `ssh <guest-user>@<ps5-ip>` uses TCP 22 when the guest's sshd is enabled
  and can bind it. Guest wildcard listeners are reachable on PS5 interfaces
  while the guest is running. Configure which services listen inside the guest.
  The PS5 boot recipe opts into `LKL_BOOT_F_FASTIDENT`,
  `LKL_BOOT_F_FASTCALL` and `LKL_BOOT_F_FASTFUTEX` without changing the guest
  image: identity syscalls, raw-syscall time queries and private futex wakes
  with no waiters may be answered without the guest CPU lease. glibc's vDSO
  time calls do not use FASTCALL. The core logs `ps5: fastfx` attempts/hits
  every 15 seconds; the compositor logs `session-fastpath` boot flags and
  identity/time hit and refusal counters after BOOT and once a minute during
  opt-in profiling. These PS5 opt-ins require a console run to qualify.
  The session's native read-only disk metadata probe logs image mount type,
  source, flags and block counts, `F_GETFL` and sparse-file `st_blocks`, plus
  the parent mount if different; it neither writes the image nor changes the
  guest's mount options. Compare this with the core's host pwritev timings when
  diagnosing a slow virtio-blk write.
  An opt-in native benchmark installer (`PROFILE_BENCH_UNDERLYING=1`) also
  tests the underlying `/user/data/lkl/...` path. Normally it requires the
  same device and inode as `/data/lkl/...`. The PS5's `/data` nullfs has a
  different device number, so this exception requires `fstatfs` to identify
  exactly a nullfs mount `/data` sourced from `/user/data`; inode, file type,
  size, mtime and the first and last 64 KiB must then match before opening
  the underlying file read-write. Any mismatch retains `/data`. The compared
  fields, mount provenance, selected path and fallback reason appear in
  `host-disk` logs. The guest image and distro settings are unchanged.
  The session watches `LKL_CTL_STATE` for guest shutdown. Orderly PID 1 exit
  requires a core that reports `LKL_STATE_F_PID1_ORDERLY` while still RUNNING;
  the compositor then issues HALT. Normal diagnostics do not poll `SNAP_CORE`.
  Bounded, read-only guest `dmesg` snapshots of EXT4, journal, recovery and
  I/O errors run after BOOT and before the power button. Before any watchdog
  or orderly HALT, a separate one-shot capture attempts core STATE (including
  dead_reason), guest task census (retrying a busy lease), per-CPU lease and
  core host-thread table, forwarding bounded records as `pre-halt` log lines.
  HALT proceeds after a five-second capture deadline even if a core control
  call or the regular diagnostics worker is stuck.
  Optional app-owned RAM donation uses Ps5Mem's `ps5/app/ps5wl_donate.c`, `-Ddonate_mib=N`,
  `-Ddonate_extent_mib=E`, `-Ddonate_c=<file>`. Extents smaller than 1 GiB use
  `LKL_RAM_F_KLEAVES` (write-back 2 MiB arena leaves); physically aligned whole
  1 GiB extents use `LKL_RAM_F_DMAP` after the core switches their initially
  uncached DMAP leaves to write-back. Old `LKL_RAM_F_LEAVES` is refused.
  The BOOT default is `N - R` MiB with `-Dboot_reserve_mib=R` (`R=0` by default,
  nonzero `R` at least 4 MiB and smaller than N); the donated slack backs the
  PS5 core's private page-table reserve. The desktop installer exposes
  `DESKTOP_DONATE_MIB`/`DESKTOP_BOOT_MIB`/`DESKTOP_ADAPTIVE`, defaulting to
  8192/8000/1: eight contiguous, 1 GiB-aligned GiB of 12 GiB direct memory
  are donated, BOOT receives 8000 MiB, and 192 MiB remains for the core's
  private page tables. The roughly 4 GiB not donated must also support
  host RADV BOs, GPUD staging, Venus buffers, and the console's own
  allocations; donating eleven GiB left too little for GL buffer mapping.
  The adaptive donor queries available direct memory and retries from the
  largest attainable whole-GiB count, releasing every failed attempt before
  DONATE; fewer than two GiB is refused. BOOT uses the **actual** accepted
  MiB minus the configured reserve if the donor accepts fewer than eight
  GiB. The session logs the largest 16 KiB-aligned direct-memory free extent
  immediately after donation and alongside live RADV BO bytes (VRAM/GTT)
  in its low-rate host-memory sampler. To deliberately choose an older
  strict fixed-size profile, set both MiB options and `DESKTOP_ADAPTIVE=0`;
  any physical discontinuity or misalignment fails before DONATE.
  The installer refuses a nonzero slack smaller than 4 MiB or BOOT larger
  than donation; adaptive profiles require at least 192 MiB reserve and a
  2..12 GiB target. The earlier 4096/4032 reserve64 profile uses the same
  options without adaptive fallback. An explicit native-app
  `PS5WL_LKL_RAM_MIB` may request less than the computed default, but cannot
  consume the reserved slack. Failure rolls back without a smaller guest.
  The native PS5 Zink/Gallium renderer is a default-off guest feature until
  **every** stock desktop GL process uses hardware. In the diagnostic
  hardware-GL build, the compositor initializes vrend/Zink and verifies both
  real virgl capsets before guest attach or BOOT. If the native renderer fails,
  it logs the EGL stage/error and stops without booting a software-only
  guest. This preflight cannot guarantee that later guest GL contexts succeed.
  Mesa's surfaceless EGL normally retries a no-DRM DRI screen only after
  setting `ForceSoftware`, even when its automatic Zink retry is requested.
  PS5 has no DRM node and builds Zink (over its real RADV), not swrast:
  `deps/mesa/patches/0008-ps5-no-drm-zink-surfaceless.patch` retries the
  existing no-fd Zink screen without setting any software-rendering flag.
  In the PS5 R4f diagnostic run, native vrend initialized OpenGL 4.6 and
  served virgl capsets 1/2; Xorg's glamor accelerated on virgl/Zink/RADV.
  After login, KWin's CONTEXT_INIT failed ENODEV and it used llvmpipe:
  **whole-session hardware GL has not passed**. No guest environment or
  distro settings are used as a workaround.
  Never call `ps5_safety_grace()` after VideoOut arms a normal user session:
  it sets a hard deadline as well as a heartbeat grace. R4e's extra
  30-second preflight grace survived BOOT's phase restore and exited a
  healthy guest. R4f leaves the interactive deadline at zero, retaining
  the independent heartbeat and BOOT bounds.
  The diagnostic launcher passes `LD_LIBRARY_PATH=/data/ps5wl` only to the
  native compositor: PS5 SDK rtld ignores RUNPATH for nested GL → Gallium →
  RADV dependencies. This path is never exported to the guest.
  Gallium links SDK libc as the console-proven lavapipe ICD does: its public
  `dlsym`/`dlclose`/`mmap` wrappers remain interposable through GOT slots
  and the SDK-private weak hooks remain uncalled. `deps/mesa/build.py`
  audits these bindings in Gallium/libGL. The compositor links Gallium
  directly before libGL; the SDK loader uses the same executable protection
  for both dependency paths, so this only changes load order. The
  side-effect-free first-page Gallium renderer-string query runs before BOOT
  and before vrend initialization to distinguish loader faults from
  protection changes; neither query alone proves guest hardware GL.
  RAM_RETURN and direct-memory release follow HALT before DETACH.
  The F5 D3-f4/D2-f4 donor-crash/arena-revocation gate passed on the console;
  this permits (but does not prove) the session experiment. Build the size ladder
  as 64/16 MiB (donation/extent), 256/16, 1024/64, then 3072/256, at most
  16 extents per call. Run each rung only after its predecessor passes.
  Default PS5 builds have neither a guest session nor donation.
  A session installer must name its frozen target core blob and adjacent
  `abi-seal.json`: set `PS5WL_CORE_BLOB` and `PS5WL_CORE_ABI_SEAL` when running
  `PS5WL_SESSION=true compositor/build.sh ps5`. In a release seal, `blob` and
  `headers_dir` are resolved relative to `abi-seal.json`, not the build's working
  directory. The build verifies the blob SHA256 against its receipt, stages only
  the blob's sealed core/bridge ABI headers, and verifies both staged hashes
  again inside `env/run`. Missing or mismatched receipts fail before compiling;
  live worktree headers are never substituted. Boot the installer only with
  the blob it names.
- Host: `src/session_cmd.c`, each op a shell command from `PS5WL_SESSION_{ATTACH,BOOT,STATE,HALT,DETACH}_CMD` (required;
  STATE exits 0 while the guest runs, 1 once it stopped) and optional `..._{DONATE,POWER,RAM_RETURN}_CMD`.

### Per-run settings

`PS5WL_SESSION_CONFIG` points to a `key=value` file shared by the compositor and
the BOOT recipe. Blank lines and lines starting with `#` are ignored. Compositor
settings (unlisted keys are left to the BOOT recipe):

| Key | Desktop default | Meaning |
| --- | --- | --- |
| `ram.donate_mib` | `5120` | Direct memory to donate, in multiples of 1024 MiB |
| `ram.boot_slack_mib` | `192` (ceiling) | Keep this much of the donation outside BOOT for hosted page tables.  Unset, the app keeps only what the core's page-table reserve needs, max(96 MiB, 1/64 of the donation) (lkl-freebsd `dfcfde539`), at most 192: a 4 GiB donation boots 4000 MiB of guest RAM instead of 3904 |
| `ram.adaptive` | `1` | `0` requires the full target; `1` may retry progressively smaller whole-GiB donations down to 2 GiB |
| `vram.mib` | `4096` | Device-local heap target in MiB |
| `sock.dir` | `/system_tmp` | Socket directory for `wayland-0`, `ps5wl-gpu-0`, `ps5wl-gpu-lkl` and `pulse/native` |
| `result.path` | unset | Absolute path to an atomically replaced JSON file containing `last_session` |

With the default donation, BOOT gets 4928 MiB; `ram.mib` or the existing
`PS5WL_LKL_RAM_MIB` can request less, within the BOOT recipe's bounds. The
desktop RAM controls require the whole-GiB DMAP build; the small-donation and
domain-0 bring-up profiles retain their compiled defaults. Flexible memory is
still 1 GiB. `override_vram_size` is `ceil(1.5 * vram.mib)` (6144 MiB by
default); it is a ceiling, not a direct-memory reservation. After RAM
donation, RADV sizes Venus's two static heaps from the direct-pool capacity left
for the title: device-local keeps the configured target where it fits, and GTT
advertises the whole capacity, because both draw from the same pool and a fixed
GTT share (960 MiB) starved games with large upload heaps (Path of Exile 2).
`VK_EXT_memory_budget` bounds the two together by the real headroom. Heap and
memory type indices are unchanged (one unified heap made every type
device-local and broke scanout export). Static sizes do not follow transient
fragmentation.

`VK_EXT_memory_budget` adds the querying Vulkan instance's tracked allocations
to its share of current headroom without exceeding the advertised heap sizes.
The `host-memory: direct_largest_free` sample is the largest extent at 16 KiB
alignment, not the sum of free bytes. An ordinary device-local BO can join
separate direct extents into one GPU VA mapping when a contiguous allocation
fails. Scanout requires a physical address and stays contiguous. The
`radv/ps5: direct alloc` diagnostics give requested bytes, alignment,
largest free aligned extent and the scatter result.

The same 15-second `host-memory:` sampler logs the process's open descriptors
(`kern.proc.filedesc`; the core and gpud threads share this table):
`host-memory: own-fds status=0 total= vnode= socket= pipe= kqueue= shm= other= special= vnode_paths= nofile_soft=`
and up to five `host-memory: own-fds vnode-top rank=N count=N path=...` lines (the vnode paths
held by the most descriptors; `-` = no path from the kernel). `total` counts descriptors and is the
sum of the six kinds (pipes include fifos); `special` is the cwd/root/text vnode references, which
have no descriptor number; `nofile_soft` is the `RLIMIT_NOFILE` soft limit (-1 unlimited). A leak is a
growing `total`, or a growing count under one path. A failed sysctl prints
`own-fds status=<errno> required=<bytes>`; the console answers ENOENT, and then the same lines come from an `fstat` sweep of descriptors 0 ..
min(`RLIMIT_NOFILE`, 2 x the highest seen last time + 256) (`own-fds via=fstat limit= highest= sock_paths=`): vnodes are bucketed by device/inode instead of path
(character devices by rdev) and sockets by listener path (`own-fds sock-top rank=N count=N path=...`). Parsing and formatting are `src/fd_census.c`
(`meson test fd-census`).

`native-cpu` logs the eight largest native thread-runtime deltas every 15
seconds, including in-process gpud and the separate `lkl` kernel process.
The sampler does not depend on the guest or the Wayland loop. The first
sample has no delta. Check `source`, `matched`, and `core_threads` before
interpreting a quiet window: threads not seen at both endpoints are not
counted, and a `pid_td` reply covers only the frontend.
The `guest-gpu` record also carries audio counters: compare `snd_tx` with
`snd_done`/`snd_io_err` for guest buffer progress, and `snd_pa_req` with
`snd_pa_bytes`, `snd_underflow` and `snd_timeout` for native sound-server progress.

Stock Linux Venus requires `VN_DEBUG=mem_budget` to expose live budgets; for a
Steam title, use launch option `VN_DEBUG=mem_budget %command%`. Static heap
reporting and scatter allocation do not require the flag.

`PS5WL_RUNTIME_DIR` overrides `sock.dir`; its parent directory must already
exist. `PS5WL_LOG_WAIT_MS` optionally delays BOOT for the log reader (default 0).
The JSON result records `clean`, positive `halt_errno` (zero on success),
`reason` (e.g. `shutdown`, `forced`, `guest_poweroff` or `startup_error`),
`donated_mib`, `boot_mib`, `vram_mib` and `override_vram_size_mib`.
`boot_errno` is the positive errno from `LKL_CTL_BOOT` (zero on success or
when no BOOT was issued). `boot_error` is the core's failure line from this
attempt, without the trailing newline, or empty if unavailable. Rootfs
and swap diagnostics identify the failed operation, target and underlying errno.

For an InnerOS build, export `PS5WL_DATA_ROOT=/data/inneros/native` before
building the compositor, Mesa, GPU server, and PulseAudio. Mesa and the native
loader use `<root>/lib` under that root; the foreground launcher passes the
same library directory as `LD_LIBRARY_PATH`. CI packages the Meson-installed
compositor, whose RUNPATH contains only this absolute library directory (not
Meson's build-tree `$ORIGIN`). The launcher logs the SHA-256 of each staged
library and the compositor before every launch. The default
`/data/ps5wl` retains its flat library layout. The data root contains
`autostart.txt`, legacy `script-input.sock`, `cache` and PulseAudio's persistent
`pulse` state; diagnostic logs, including fatal records, go to the PC's TCP
collector instead.

Tests (host): `meson test` (keyroute, quitprompt, session), `compositor/tests/session_ps5.sh` (the real PS5 path: session.c + session_ps5.c + the donation library + the BOOT recipe against fakes of the loader library, direct memory and the core; with and without donation; stages sources from the lkl-kernel tree, `LKL_TREE`/`ML_LIB_DIR`) and `compositor/tests/quit-session.sh` (headless compositor, keys
typed through a virtual keyboard, SIGTERM escalation, SIGUSR1 and unsolicited guest poweroff).
`meson test session-runtime` tests config parsing; `PS5WL_SESSION_CASE=runtime compositor/tests/session_ps5.sh`
tests default and configured desktop BOOT captures and the native PID 1 exit path.

## Nested gamescope

gamescope's Wayland backend (`src/Backends/WaylandBackend.cpp`, `Init()`) refuses to start unless the outer compositor offers wl_compositor, wl_subcompositor,
xdg_wm_base, zwp_linux_dmabuf_v1 (v3+), wp_viewporter, **wp_presentation**, **zwp_relative_pointer_manager_v1**, **zwp_pointer_constraints_v1** and wl_shm.
ps5wl lacked the three in bold: they are added (`wlr_presentation_create`, relative-pointer manager, pointer constraints). Constraints follow pointer focus
(one active constraint): a locked pointer does not move and gets relative motion only, a confined pointer is kept inside its region, absolute motion is ignored
while locked. `compositor/tests/gamescope-protocols.sh` drives it end to end on a headless ps5wl through a virtual pointer (presentation feedback, relative motion,
lock/unlock, confine at the region edge); `registry-dump` (the smoke test) now requires the three globals.

For B17's **PS5 S1+S2** path, the default PS5 build selects process-shared RADV (not pixman).
`wlr_renderer_init_wl_display` and the host-memory `zwp_linux_dmabuf_v1` v4 fallback on a renderer without a DRM fd
offer Linux render-node feedback (`main_device` and tranche target, each 8 bytes, `0xe280`) and LINEAR ARGB/XRGB
data-pointer import; `ps5_dmabuf_wait_idle` orders reads after gpud's guest work. This uses the guest's shared blob
memfd, not a host DRM fd.

`compositor/tests/gamescope-s2-host.py` builds an ASan/UBSan Vulkan ps5wl analogue with lavapipe and opens the
S2 dma-buf client **concurrently** with the nested-gamescope protocol client. It checks v4 feedback, both device
encodings, LINEAR formats, rejected invalid buffers, the three gamescope globals, presentation, relative/locked/
confined pointer behavior and captured GPU-composited dma-buf pixels. The runner's Vulkan library and
no-external-fd settings apply **only to the host fixture**, never as Linux guest acceptance settings. This proves
the ps5wl protocol/composition path offline, **not** real PS5 RADV/Venus or stock gamescope/Proton pixels.
The hardware row still requires those pixels, the input behavior and cleanup under load before it passes.

Per C24 revision 6, nested desktop sessions are Ubuntu 24.04 Plasma 5.27/QPainter and weston/pixman; KWin 6
distributions use B18 KMS first. Stock SteamOS/Bazzite gaming-mode `gamescope-session` also needs B18+S1 KMS
and its separate Steam first-run update gate; do not count a nested desktop run as that shipped gaming mode.
Stock GL on a Venus-only card is llvmpipe parity, not an expected zink/KWin-GPU-GL B17 result. Arch's packaged
nested gamescope still lacks an i386 gamescope Vulkan WSI layer for PE32 Proton-GE Valley; see the strict
`artifacts/wine-venus/gamescope-nested/README.md` verdict in lkl-kernel rather than marking that row passed.

### Autonomous PS5 console queue (firmware 10.60)

The g18 resident-loader session ladder qualified **64/16, 256/16 and
1024/64 MiB**, but **3072/256 MiB is NOT QUALIFIED**: its guest could not
run or halt normally under native page-table-page pressure. Ps5Runner-2
owns the console lock; no row is retried without a relevant fix.
Launch all payloads through `~/lkl-kernel/ps5/console.py
run ABSOLUTE_ELF --name lklfb-unique-name.elf`, never through `ps5ctl run`.
Read-only `~/ps5_wayland/tools/ps5ctl screenshot --port 9531 --output
ABSOLUTE_PNG` is permitted. Capture real exits, TCP logs and completed scanout
under `build/ps5/evidence/winevenus/`; stop only receipt-identified exact PIDs.
The diagnostic compositor builds use a **PS5-only** 90-second shutdown timer,
not Linux guest configuration. Each foreground app must log `bounded hardware
validation timeout; releasing VideoOut` and `compositor clean shutdown`.

1. **KLEAVES session ladder: 64/256/1024 passed, 3072 failed**:
   g18's `ps5wl-install-kleaves64-precommit-fullscreen-bounded90.elf`
   attached and bound, donated four 16 MiB extents, then logged
   `session: guest booted` (`g18-k64-fullscreen-compositor.log:86-99`).
   After its 90-second bound, `RAM_RETURN rc=0 donated=0 taken=0 nruns=0`,
   compositor EXIT 0, core ring `process_exit` DEAD + bounded HALT errno 0,
   table returned errno 0 and audit CLEAN, FINI PASS. Client TCP 9681
   did not open, so no Wayland/Windows guest-client verdict follows.
   The `direct memory available ... DIFFERS` line is measured before
   gpud, Pulse and VideoOut finish releasing their live buffers, not
   after app exit; the read-only g18 kernel-dmem survey after exit matched
   its initial free unit0 (0x5400000), but it is NOT a snapshot of the
   app's separate 12 GiB direct-memory pool.
   An initial 256/16 *installer only* reported `direct memory pool 0`,
   available -1, rc=-1 (`g18-k256-installer.log:9`): background installers
   cannot query the foreground BigApp's direct-memory budget. No 256 MiB
   app was launched or RAM donated; PREPARE and FINI passed. The failed
   installer-side check was removed. The ladder's replacement installers
   under `build/ps5/session-elfs/` match
   `ps5wl-install-kleaves*-foregroundgate-bounded90.elf` for 256, 1024
   and 3072 MiB. Each bounded foreground app logs before wl_display,
   gpud or VideoOut allocates and before attach:
   `foreground direct memory pool 12884901888 bytes, available 12884901888 bytes rc=0`.
   If the foreground pool isn't fully available, that validation app
   refuses guest startup before attach and exits; stop the ladder.
   Each successful app must pass attach/BIND, its 16/16/12 extents'
   DONATE, `guest booted`, bounded EXIT 0, empty RAM_RETURN, core
   process-exit HALT and audit CLEAN, then guarded FINI. Stop at the first
   failure; do not confuse the compositor's in-flight teardown snapshot
   with its early foreground snapshot. Reinitialize core with
   `core:2:prepare=1` before each rung and `core:2` FINI afterward;
   never run a second resident loader on this boot.
   The corrected 256/16 installer SHA `f9be875b…` and 1024/64 installer
   SHA `f05cdebe…` each logged a full 12884901888-byte foreground pool
   (the latter confirms the previous app's release), attached and bound,
   donated 16 extents, BOOTed a guest, ran until bounded EXIT 0, returned
   the donation empty, and passed core HALT/table return/audit CLEAN and
   guarded FINI. Receipts: `g18-k256-fg-compositor.log` and
   `g18-k1024-fg-compositor.log`; previous=True FINI rings under
   `artifacts/ps5/20261120T170822824356Z-loader-g18-k256-fg-f/` and
   `artifacts/ps5/20261120T171234820797Z-loader-g18-k1024-fg-f/`.
   The 3072/256 installer SHA `99adb48e…` also had a full foreground
   pool, attached and bound, donated 12 extents, received `guest booted`,
   and exited at the 90-second bound with empty RAM_RETURN and FINI. But
   its previous=True ring
   `artifacts/ps5/20261120T171641847361Z-loader-g18-k3072-fg-f/`
   reports `core_halt result=0 linux_halted=0`, ptpool free 676/8241
   below floor 1024, refused 4459/4860, lowest 643; 2443 ring entries
   were overwritten by refusal logs. Ps5Core traced denied guest
   page-table allocations (-EAGAIN/SIGBUS), so guest processes could
   not complete cooperative shutdown. Core's bounded forced DEAD drain
   succeeded, then returned the donated table and audited CLEAN;
   cleanup is safe but the guest row **failed**, not a usable 3 GiB
   session. A read-only post-exit survey found ptpool free 4568, versus
   4628 on the initial g18 survey: this is transient pressure while the
   compositor and guest run, not a cumulative leak. A fresh reboot
   alone is not an established fix; reduce concurrent PT-page demand
   before any changed 3072 MiB row. Do not repeat passed lower rungs.
   The changed 3072/256 candidate keeps the 12 physical extents but
   DONATEs one mapped 256 MiB extent per call, reserving the same exact
   virtual address over its own previous mapping before the next call.
   This caps simultaneous donor-view page tables at one 256 MiB window
   rather than twelve. Every batch uses KLEAVES; QUERY checks cumulative
   bytes and runs, and a rejected batch returns the full table before
   releasing physical memory. If reserve/unmap fails, the next mapping
   receives a fresh VA; an unmap failure never licenses fixed reuse.
   The fake-PT-pmap host test (which retains PT pages after unmap) and
   the actual PS5 session-ops host test passed. **This candidate is
   host-tested, not PS5-qualified** until the changed 3072 row boots
   a usable guest, halts normally, and audits clean. Do not rerun 64,
   256 or 1024 merely to reach it.
   The window experiment is paused: a corrected read of the core's PT
   free-list showed earlier boot-session depletion, not isolated donor-view
   cost. The next live target instead uses the core's **console-proven
   guest-lifetime write-back DMAP switch**: a 4096 MiB session requests
   four whole, physically 1 GiB-aligned 1 GiB direct-memory extents and
   DONATE with `LKL_RAM_F_DMAP`; the bound core switches their 1 GiB DMAP
   leaves WB only until HALT/RETURN. The app maps its views only for DONATE
   and unmaps them before BOOT; the root recipe defaults to its compiled
   4096 MiB, `/data/lkl/root.img`, `/sbin/init`, native Venus/Pulse sockets
   and a fullscreen scanout on ps5wl's Wayland socket. The changed fake
   allocator and real session-ops host tests passed. The first g20
   desktop900 console run donated all 4 GiB (one coalesced physical run),
   then entered BOOT without returning; its independent **60-second
   startup watchdog** closed VideoOut long before the configured 900-second
   validation and no guest log was collected. The row is **inconclusive**,
   not a guest failure or success (`artifacts/ps5-loader-review/
   g20-desktop900-compositor.log:78-83,3626-3628`). In g21 the corrected
   900-second startup phase kept the worker alive and streamed kernel printk,
   showing guest Linux reached virtio-gpu but logged `timed out waiting for
   cap set 0` at boot +5 seconds (`g21-desktop900-safe-compositor.log:96-408`).
   No further guest printk or BOOT return appeared before the 900-second
   validation deadline; the old safe watchdog closed VideoOut and deferred
   exit, leaving the bound app resident (`:52787-52789`). This is a **stuck
   BOOT / GPU timeout**, not a guest desktop or clean-return verdict.
   ps5wl's in-process gpud vtest accept and per-client threads are
   independent of the blocking BOOT syscall, and the kernel GPU worker's
   Wayland presenter committed its initial toplevel 9 ms after BOOT entry.
   g23's diagnostic run established gpud's vtest handshake and GET_CAPSET
   succeeded in 0 ms (160 bytes), and the core cached that capset, but its
   GPU worker received zero control-queue requests through at least the
   first 105 seconds. The guest timed out waiting for cap set 0 at +5.127 s,
   continued to enumerate virtio-gpu and virtio-blk by +10.169 s, and
   emitted no later mount/init printk in that interval
   (`artifacts/ps5-loader-review/g23-gpu-diagnostic-compositor.log:98-102,
   478-479,791-796,6633`). The cause was core queue validation against
   `resv_base` instead of the donated DMAP's `ram_kva`: it silently left
   virtqueue `ready=0` and dropped the GPU and block requests. m3ao used
   Ps5Core's corrected RAM base and got through BOOT with GPU requests and
   root mount / PID 1; that is the changed-row test of this defect, not a
   desktop acceptance pass.
   At +190.9 seconds the 180-second silent-printk bound fired, HALT returned,
   BOOT unwound with rc=-96, RAM_RETURN restored DMAP, all 4 GiB extents were
   released, and the compositor exited cleanly (`g23-gpu-diagnostic-
   compositor.log:11454-11498`). This proves the bounded BOOT safety path,
   **not** a Linux guest desktop pass.
   In m3ao the stock Ubuntu systemd and cloud-init reached SDDM; it started
   Xorg on VT2, but Xorg repeatedly aborted with SIGABRT, and the greeter
   aborted when Qt's xcb platform plugin could not initialize. The compositor
   screenshot showed the separate *native demo*, which the ordinary installer
   autostarted above the guest's presenter; it did not show the guest. Guest
   `flip_done` / KMS commit timeouts followed, with just three presenter
   frames (`g23-m3ao-gpu-snd-compositor.log:1187-1191,1404-1405,1468-1478,
   1574-1577,4139-4140`). Identical 0x1200 CTX_CREATE/0x1204 attach
   refusals occur on FreeBSD when Mesa probes virgl on a Venus-only device,
   so those errors alone do not establish Xorg's abort cause. The next
   desktop installer empties the native demo autostart, keeps the guest
   presenter fullscreen/frontmost, and streams Xorg and SDDM's stock logs
   for a specific `(EE)`/fatal cause. It does not alter guest configuration.
   m3ap did not exercise that new installer: resident **old** installer PID 100
   still held port 9581, and its log shows
   `autostart=/data/ps5wl/bin/ps5wl-demo.elf`; the HTTP request launched its
   old compositor. The new installer ELF had been uploaded but did not install.
   The screenshot therefore still showed the native demo; no verdict on the
   no-demo code is possible. Independently, m3ap's changed *core* trace
   established a presenter flip stall: for each of indices 0, 1 and 2 the
   actual `wl_buffer.release` arrived **before** `wl_callback.done`. Core
   `gpu_sc_buf_release` dropped releases for an in-flight index instead of
   remembering them; once all three indices were busy, scanout stopped
   presenting (`g23-m3ap-xorgtrace-compositor.log:9096-9106,9511-9513`).
   The core now latches an in-flight buffer's early release and applies it
   after its frame callback (also after the 200 ms callback timeout), rather
   than reclaiming any buffer without a real release. Its mocked-compositor
   host regression sends release before done on six consecutive flushes and
   passed; removing the latch makes that regression fail. In m3ar on PS5 the
   guest scanout advanced past 24 frames, so the three-buffer deadlock is
   resolved; Xorg still aborts for an independent reason.
   m3ar verified the updated no-demo installer/compositor, and the guest's
   read-only Xorg log showed it opened virtio-gpu as `/dev/dri/card1`, while
   Linux's unused VKMS oracle occupied `/dev/dri/card0`. Xorg initialized
   `modeset(0)` for virtio and an extra `modeset(G0)` for VKMS before aborting
   while the libinput tablet's cursor was initialized (stack includes
   `xf86DestroyCursorInfoRec`, `miPointerUpdateSprite` and
   `WindowHasNewCursor`, `g23-m3ar-xorgtrace-compositor.log:223,249-257,
   2668-2671,2731-2750`). FreeBSD Route K's passing stock Ubuntu guest
   instead uses `--no-oracle`, which appends `vkms.disable=1
   snd_aloop.enable=0` and enumerates only virtio `/dev/dri/card0`. The PS5
   BOOT recipe now supplies the same kernel command-line flags; the fake-core
   DMAP session host test asserts them. This is kernel/core-side parity, not
   a stock distro setting. m3ar proved `vkms.disable=1` leaves only virtio
   card0 in the current Xorg log; apparent card1/vkms card0 entries were
   replayed from the previous boot's `Xorg.0.log.old`. Xorg still dies of
   SIGBUS, not a proven dual-card cursor assertion. The desktop remains
   unqualified until a PS5 row reaches Xorg/SDDM's greeter, shuts down
   cleanly, returns donated RAM and passes the audit.
   BOOT now requests an app-owned HALT after 180 seconds without new guest
   printk or 900 seconds total (whichever is first); if HALT returns EBUSY,
   ps5wl retains the donated RAM and retries before DETACH or process exit.
   The independent three-second main-loop heartbeat watchdog still closes
   VideoOut on a stall but defers exit while the startup worker runs.
   After successful BOOT it starts read-only stock `journalctl --follow`
   and `tail -F` of `/var/log/Xorg.0.log`, its `.old` file and
   `/var/log/sddm.log` after 30 seconds. Both stream through the core's
   console ring into the compositor log; the latter follows Xorg restarts.
   The same read-only guest-process stream discovers the logged-in user's Steam
   console/content logs and recently modified Proton and UE game logs every
   five seconds. It follows up to 24 files, limiting each file's output to
   one ordinary, one error, and two fatal lines per second; UE crash text is
   followed and up to eight binary crash artifacts are reported by pathname,
   not dumped into the text console. Nothing is written to the guest.
   For PS5 quartet diagnostics the compositor spawns a read-only `/bin/sh -c` that
   runs `/usr/bin/cat /proc/lkl_quartet 2>&1`, prints `quartet-cat status=N`,
   and exits with that status, once after the journal reports Xorg's death
   (the Apport executable line, matched across console reads), and once
   before KEY_POWER/HALT ends the session. Both processes get a bounded
   one-second nonblocking WAIT while stdout/stderr is drained; a failed child
   or incomplete snapshot is reported, never mistaken for a zeroed report.
   m3as spawned bare cat successfully (pid 679) but streamed no quartet line.
   m3au's shell reported the full proc snapshot, `quartet-cat status=0` and
   WAIT status 0 (`artifacts/ps5-loader-review/g23-m3au-quartet-status-compositor.log:
   9031,9192-9209`). Xorg's fault was `SIGBUS -EOPNOTSUPP`, quartet
   rehome refusal why 6, VA slot 1 versus PFN colour 0 in a
   `VM_PFNMAP|VM_DONTEXPAND|VM_DONTDUMP` DRM GEM shmem VMA. Ps5Mem corrected
   the kernel's DRM fake-offset placement; m3av confirmed zero SIGBUS counters
   but Xorg still failed, this time with SIGSEGV at address 0. Ps5Core
   disassembled `modesetting_drv.so+0xecfb` as the hardware-cursor upload into
   a NULL `cursor_bo->ptr`: the cursor dumb buffer's shared mmap had failed.
   `shared_unaligned_mmap 1` identifies the remaining `file ? pgoff : 0`
   colour check in `kernel/mm/mmap.c`; Ps5Mem fixed that check for m3aw.
   `CONFIG_VT=y` already serves Xorg's VT2: the PS5-only `VT_CONSOLE=n`
   controls console registration, not this cursor fault. The changed m3aw
   core BOOTed and showed the stock Ubuntu SDDM greeter, login prompt and
   `Desktop Session: Plasma (X11)` on the PS5
   (`build/ps5/evidence/winevenus/g23-m3aw-mmapcheck-greeter.png`;
   `artifacts/ps5-loader-review/g23-m3aw-mmapcheck-compositor.log:8853-8859,
   8958-8963,9131`). After the user's manual login, the PS5 screenshot
   `build/ps5/evidence/winevenus/g23-m3aw-plasma-login.png` visibly showed
   the stock Plasma X11 wallpaper, panel and clock at 1920x1080; the guest
   reached `graphical-session.target` with `plasmashell` pid 1028
   (`artifacts/ps5-loader-review/g23-m3aw-mmapcheck-compositor.log:
   33318-33323,33647-33651`). No SIGBUS appeared before either capture.
   No guest files, package settings or ps5wl-side mapping workaround changed.
   Screenshots continue at 30-second intervals on TCP 9531. The 4 GiB desktop
   remains **unqualified** pending guest shutdown, RAM_RETURN and audit CLEAN;
   the logged-in screenshot proves presentation but not completion. Repeated
   stock `plasmashell` `mprotect failed in ExecutableAllocator::makeExecutable:
   Permission denied` messages are under investigation as a possible
   kernel hostshm memfd `VM_MAYEXEC` restriction; do not call a JIT-degraded
   desktop a passing row without isolating the mapping and cause.
   For VT_CONSOLE-enabled desktop blobs, the PS5 BOOT recipe retains
   `vkms.disable=1 snd_aloop.enable=0` and adds `console=tty0
   console=ttyLKL0` in that order: the intent is to mirror printk on the
   framebuffer's VT1 while leaving `/dev/console` on the core ring. Once,
   30 seconds after BOOT, the guest console follower runs a bounded, read-only
   snapshot of `/proc/cmdline`, `/proc/meminfo`, `/proc/buddyinfo`,
   `/proc/lkl_projection`, `/proc/lkl_shmem` (m3ay and later), the first 50
   lines of `/proc/vmallocinfo`, `dmesg -l warn,err` (first 50 lines), and
   the graphics device nodes. The snapshot reports its command/WAIT status;
   no guest files or settings are altered. m3ax's
   first build lacked the `/proc/cmdline` addition but proved the other
   snapshots: `fbdev-shmem` setup failed `-ENOMEM` by guest time 0.066 s,
   `/sys/class/graphics` was empty, `/dev/fb*` absent, and the snapshot WAIT
   completed status 0 (`artifacts/ps5-loader-review/g23-m3ax-vt-fbdev-compositor.log:
   461-477`). Its line 275 showing `console=lkl_console` came from
   `/var/log/Xorg.0.log` with guest monotonic 7118.346, **before** m3ax boot
   at 9173: it is a prior-boot Xorg replay, not evidence of m3ax's live
   cmdline. m3ay's replay of **m3ax** `Xorg.0.log` does show `console=tty0
   console=ttyLKL0` (`artifacts/ps5-loader-review/g23-m3ay-vt-shmem-compositor.log:
   261-266`). m3ay narrowed the remaining fbdev failure to
   `drm_client_buffer_vmap failed ret=-12`; `/dev/fb*` remained absent
   (same log:567-583). Its `/proc/cmdline` and `/proc/lkl_shmem` snapshot
   content was lost **after reading**: `guest_process_drain` read 2048-byte
   chunks into PS5 wlroots' 1024-byte logger, so the long prior-boot
   Xorg tail replay clipped the following report. The shell exited and
   the shared stdout ring cannot be rewound. The session now takes the
   read-only snapshot **before** spawning journal/Xorg followers and
   drains 512-byte chunks from both stdout and the kernel printk ring
   (still at most 16 KiB/channel/callback). On the first `LKL SIGBUS`
   printk, even when its marker straddles ring reads, it takes a separate
   bounded read-only `/proc/lkl_projection` snapshot immediately rather than
   waiting for Xorg's Apport exit marker; the existing session-end snapshot
   remains. Every 10 seconds after BOOT, one read-only guest `awk` process
   samples `/proc/loadavg`, `/proc/pressure/{cpu,memory}`, the first
   `/proc/stat` line, `/proc/lkl_{projection,shmem}`, `/proc/meminfo`
   (including MemFree, AnonPages, AnonHugePages and ShmemHugePages),
   `/proc/vmstat` (including thp_fault_alloc, thp_fault_fallback,
   thp_split_page and thp_collapse_alloc), and `/proc/buddyinfo`.
   It attempts `/proc/slabinfo` for the top ten slabs by active bytes;
   unreadable slabinfo is reported but does not disable the other samples.
   The small non-projection core-counter records retain their explicit
   420-byte clipping marker; projection counters are grouped by key family
   (fault, map2m, sigbus, projection-queue, stages and other)
   and split only on complete key/value boundaries. Each `pq_*` record
   occupies its own line so lock, flush, lookup and project stay attributable.
   Memory and THP counters likewise split
   into complete labelled lines below 240 bytes. Each `pstage_*` record is
   relayed separately. Periodic sampling keeps at most one guest child:
   if it outlasts the sampling interval, the diagnostics worker keeps
   polling it without waiting and resumes the cadence once it is reaped. Host replay
   checks the real awk script against a full projection and THP fixture,
   including late map2m counters; production-size
   fake-core tests cover the ten-second cadence.
   All guest console reads and read-only SPAWN/WAIT snapshots run on a
   dedicated diagnostics worker, not ps5wl's Wayland event loop. Its
   single-slot request queue skips a tick if a prior guest command is still
   running; a nonblocking socketpair signals completion. The worker stops
   before core DETACH so guest diagnostics never use a detached core.
   On m3bd R0-v3, the PS5 page-table reserve served pages with zero refusals.
   It only activates when the BOOT RAM length leaves donated slack, hence the
   desktop profile above donates all four 1 GiB extents but BOOTs 4032 MiB;
   the 10-second sampler remains enabled.
   The 12 GiB desktop profile retains the 10-second guest sampler
   and takes read-only, complete `/proc/lkl_projection` plus `/proc/lkl_shmem`
   reports after the first kernel `LKL SIGBUS`, 60 one-second polls after
   a live SDDM user-login PAM marker, and before HALT. The journal follower
   uses `--lines=0` so old journal entries cannot fake a current login;
   snapshot lines longer than 400 bytes are split rather than truncated.
   Before m3bh the PS5 BOOT recipe set `netdev=0`: the m3be guest saw only
   `lo`, so networkd waited ~120 seconds for a NIC that could not appear.
   The m3bh core implements a PS5 host-socket NIC with NAT gateway
   `10.0.2.2`, guest DHCP address `10.0.2.15`, and DNS `1.1.1.1`/`8.8.8.8`.
   The corresponding recipe now sets `netdev=1`, provides the guest's
   `netdev_ipv4`, and removes its temporary kernel-cmdline mask of
   `systemd-networkd-wait-online.service`; the replacement stock Kubuntu
   image contains NetworkManager and the installer-provided
   `01-network-manager-all.yaml` netplan renderer instead. A one-shot,
   asynchronous guest process waits up to 180 seconds for the D-Bus system
   socket, active NetworkManager and an IPv4 address on eth0. On readiness,
   it prints the address, routes, resolver, NetworkManager status, DNS lookup,
   gateway ping and bounded Ubuntu archive HTTP result to the existing
   read-only console stream. On timeout it prints the missing prerequisites
   and pertinent systemd/NetworkManager journal before the same probe.
   Neither path blocks ps5wl's heartbeat or edits the guest.
   The previous 4 GiB image omitted `kwin-x11`, NetworkManager and Firefox
   because its desktop install suppressed APT Recommends. Its package list
   contained 1225 entries, missing 980 names from Kubuntu's official 24.04.4
   ISO manifest. The replacement root is built from `kubuntu-desktop` with
   Recommends, contains 2057 packages, and differs from the 2112-package ISO
   manifest on 143 names (including the live installer, kernel/bootloader,
   firmware, locale and input-method extras). All requested desktop paths
   are present: `kwin-x11`, NetworkManager, `plasma-workspace`, SDDM,
   `vulkan-tools` (`vkcube`), `mesa-utils` (`glxgears`) and Ubuntu's stock
   `firefox` snap shim. On an offline Xvfb display the stock container
   launched `kwin_x11 --version` (5.27.11), rendered a `vkcube --c 1`
   frame on llvmpipe, and launched `glxgears -info` on llvmpipe. Canonical's
   `snap prepare-image --classic` seeded signed stable Firefox, its bare
   and core26 bases, and gnome-core26, mesa-2604 and gtk-common-themes
   content snaps; snapd installs them on first boot. The snap launcher
   cannot be run before first-boot seeding and remains unqualified on
   the guest. The clean 8,371,830,784-byte replacement image is
   `lkl-kernel/build/winevenus-kubuntu-24.04/root-kubuntu-stock.img`
   (SHA256 `c24735a2c2de03e5a59d863de5ee751e621994bc185aad333d2c8902c8ccea53`);
   it retains the former root's ext4 UUID. The console owner backs up the
   live root before atomic replacement; no guest packages or settings
   were changed in place.

   For future stock image builds, subtract the ISO's
   `casper/filesystem.manifest-remove` from its live `filesystem.manifest`
   before comparing installed packages: the current root is missing
   `ubuntu-kernel-accessories` and its 16 stock userland
   dependencies/recommendations. `tools/kubuntu-image/build-stock.sh`
   now installs that real Ubuntu meta-package (including BPF tools, C/Clang
   development dependencies, `ieee-data` and `python3-netaddr`) before exporting
   the next root. It does not add a generic kernel, kernel modules, firmware,
   microcode or GRUB; LKL supplies the kernel. This does not alter the already
   deployed user's root.

   The tracked build recipe `lkl-kernel/tools/kubuntu-image/build-stock.sh`
   obtains the approved Ubuntu base tarball from the dated Canonical URL pinned
   in `sources.lock.json` (SHA256
   `820311e238ea34d76a8ca2643d6c01065212e9417109e7397d70472a236df261`);
   the ISO package comparison uses
   `https://cdimage.ubuntu.com/kubuntu/releases/24.04/release/kubuntu-24.04.4-desktop-amd64.manifest`
   (SHA256 `f2a1bb1b8dca01eb8b81713a27700801f3f4e845f7ea07c4c937d5e822c495ec`).
   The fixed 12 GiB run on m3bf failed at the twelfth
   `AllocateDirectMemory(1 GiB)` with `0x80020023` after eleven physically
   contiguous GiB had been mapped; all eleven were released without DONATE
   or BOOT (`artifacts/ps5-loader-review/g24-m3bf-reserve192-compositor.log:
   74-88`). The adaptive donor is the changed next row: its fake-core
   eleven-of-twelve host regression covers full release before retry,
   one 11 GiB DMAP donation, BOOT 11072 MiB and complete RAM_RETURN.

   m3bk loaded this replacement root (`root_size=8371830784`), donated
   eleven contiguous GiB, and BOOTed 11072 MiB with a 192 MiB page-table
   reserve (`artifacts/ps5-loader-review/g24-m3bk-kubuntu-netready-compositor.log:
   72-89`). The new readiness-gated probe found NetworkManager and DHCP on
   its first poll: eth0 `10.0.2.15/24`, default gateway `10.0.2.2`, DNS
   lookup and gateway ping succeeded, and the Ubuntu archive returned
   HTTP 200 (same log:1038-1078). SDDM authenticated the user's manual
   Plasma **X11** selection on VT2; `plasma-kwin_x11.service` started and
   `plasma-workspace-x11.target` and `graphical-session.target` became
   active (same log:1217-1228,1395,1543-1545). The console owner confirmed
   the greeter and logged-in desktop on screen. Firefox snap installation
   and browser launch remain unverified, as do HALT and RAM_RETURN for this
   still-live session; the desktop result does not imply those passes.

   g16's first 64/16 attempt **failed before donation**: root image,
   INIT+PREPARE and installer passed, but `ml_attach` returned step 16 and
   ps5wl fell back to a plain compositor. It exited cleanly at the bounded
   timeout; that is not a guest-session pass. A suspected race in the loader's
   whole-table `sysent` comparison (`sy_thrcnt` accounting on live threads)
   led to a ps5wl-staged fix that excludes only that word; its host regression
   passed, but **g17 still failed at the identical attach step 16** before
   donation. The race was not the established cause. g17's resident loader
   completed normal FINI, and its orphaned installer was stopped by exact PID.
   A changed diagnostic ELF on the same resident loader (then FINI)
   identified the actual failure point, not merely the return code:
   the **second** `verify_p3_clone` compared syscall slot 362 offset 0;
   stock word `0xffffffffc48267f8`, clone word zero. The first complete
   clone verification had passed, as did the module/hello-route writes.
   See `artifacts/ps5-loader-review/g17-k64-diag-compositor.log:75-78`.
   The 256+ rows remain unrun.
   Offline comparison: successful G1/G2 probe apps (`artifacts/ps5/`
   `20261120T070012649063Z-app-m1-g1app/body.log` and
   `20261120T070124952687Z-app-m1-g2app/body.log`) had PID 127/131,
   UID 0, and `ml_attach rc=0` after roughly 15/16 ms. g17's installed
   ps5wl BigApp was PID 107, UID 0, and failed at step 16. `ml_attach()`
   takes **no arguments** in any of them: it obtains the calling process
   and requires the same firmware stock vector/table addresses. The G1
   `0x80` ATTACH and G2 `0x180` ATTACH|BIND flags occur **after** a successful
   `ml_attach`, exactly as ps5wl's `0x180`; they cannot explain step 16.
   Unlike the probes, g17's ps5wl had already started gpud, a flip-waiter
   thread, native RADV, 250 Hz input, and embedded PulseAudio at attach;
   native demo autostart is now deferred until after session startup.
   The offline stock kernel image
   `~/ps5_kernel/kernel_1060.bin`
   (SHA256 `fc93309f12ec9c271ee9284d69761514aa4790fea48ad6913a924543185eee01`)
   names **syscall slot 362 `kqueue`**: the syscall-name pointer array
   at raw `0x2424fa0` indexes `kqueue` at 362; the static sysent at raw
   `0xe71500` has `sy_narg=0` and `sy_call=0xffffffff9bf067f8`.
   The g17 logged original word equals that `sy_call` relocated by
   `0x28920000`, although the diagnostic reported the difference at
   slot offset zero. Neither a Pulse module's ownership of the slot nor
   the cause of the shifted original/zero clone is established; do not
   mask slot 362 or infer a writer without evidence.
   A second g17 K64 ELF logged four PA modules and
   `embedded PulseAudio 17.0 ready`, then the compositor watchdog fired
   `main-loop heartbeat stalled >3s` / EXIT 124 before attach/donation
   (`artifacts/ps5-loader-review/g17-k64-audio-compositor.log:73-79`).
   Its guarded resident-loader FINI passed with attachments and
   router/module inflight all zero; installer PID 118 was stopped by
   exact PID. A bounded-startup-phase ELF then logged all four modules
   and `ready` yet refused attach after five seconds, reporting
   `audio modules did not become ready`
   (`artifacts/ps5-loader-review/g17-k64-safe-compositor.log:76-82`).
   Its guarded FINI passed with zero attachments/inflight; installer
   PID 123 was stopped by exact PID. A fourth g17 K64 run with the
   asynchronous start and atomic readiness flag likewise logged all four
   modules and `ready`, then falsely refused attachment after five seconds
   (`artifacts/ps5-loader-review/g17-k64-replay-compositor.log:81-85,392`).
   The compositor continued flipping and exited cleanly at its bound;
   guarded FINI passed with zero attachments/inflight and installer PID
   2930 was stopped by exact PID. None of these runs attached, donated,
   or booted. The earlier host log replay **synthesized** readiness by
   calling `ps5wl_audio_signal_ready()` on seeing a line of text; it did
   not exercise the live embedded audio worker's publication and could
   not establish whether the live gate would accept it.
   Syscall 362 is stock `kqueue`, so the unproved audio gate and its
   publisher have been removed entirely. The potentially blocking
   attach/donate/BOOT still runs on a worker while the Wayland main loop
   heartbeats, under a bounded 60-second startup lease. The real g17
   diagnostic, watchdog and false-refusal excerpts are archived under
   `~/lkl-kernel/artifacts/ps5-loader-review/`; the host replay of those
   sequences covers asynchronous startup but cannot prove live audio
   readiness. A gate-free g17 run reached `ml_attach` but failed the
   **first** clone verifier at stock syscall slot 664 offset zero: expected
   argument count 3, observed a process-looking kernel pointer
   (`artifacts/ps5-loader-review/g17-k64-nogate-compositor.log:55-79`).
   The 10.60 firmware profile in the G1/G2 probes and ps5wl is byte-identical;
   their table addresses and the compiled `copy_kernel_region` are the same,
   and the loader reserves all 64 KiB for a 35 KiB cloned sysent table.
   The SDK's `crt1.o` instead shares one process-global kernel-copy pipe
   across threads, and its `kernel_copyin/out` report success for any
   nonnegative raw read/write, even a short transfer. The first attempted
   process-wide wrapping build, SHA `9fdf4905…`, started an installer child
   but never opened compositor port 9530; the loader PREPARE and FINI passed,
   but there was **no ml_attach verdict** (`g17-k64-kcopy-*.log`). Offline
   disassembly identified a startup regression in that build:
   `_start->__crt_start` invokes CRT `__kernel_init` and `__patch_init`,
   which call the wrapped kernel-copy functions before imported pthread
   symbols are resolved. The corrected session passes these early,
   single-threaded CRT copies through unchanged, then enables one
   process-wide kernel-copy mutex at the start of ps5wl's `main()` before
   any compositor threads run. From then on every linked CRT kernel-copy
   call is serialized and raw pipe transfers complete exactly or fail on
   EOF. The host regression covers pre-main pass-through plus eight
   concurrent fake-pipe callers, forced short transfers, EOF and errors.
   The source-fixed g17 K64 session now completed `ml_attach` and core BIND,
   donated four 16 MiB extents (64 MiB) successfully, then returned `-ENOENT`
   from the app's BOOT recipe before any core BOOT entry
   (`g17-k64-kcopyready-compositor.log:77-85`; FINI had no attachments/inflight).
   The `/data/lkl/root.img` image was verified by FTP; the recipe instead
   opened a single default directory `/system_tmp/ps5wl` that the live
   compositor never creates. gpud, PulseAudio and Wayland use the three
   distinct socket locations above. The corrected BOOT recipe opens their
   actual directories and passes their real basenames to GPU, audio, scanout
   and bridge; host tests cover each dirfd/name and donor/no-donor variants.
   The next g17 native-paths run passed attach/BIND and DONATE64, entered
   BOOT and aborted in libc `__assert` (EXIT 134,
   `g17-k64-nativepaths-compositor.log:86-141`); the network became
   unreachable before guarded FINI. A user reboot restored the console
   but destroyed g17's in-RAM core ring; its exit cleanup is unverified.
   Symbolizing the seven logged frames against the exact built ELF maps the
   abort to wlroots `wlr_xdg_surface_schedule_configure`'s
   `assert(surface->initialized)` via ps5wl's fullscreen callback. The
   kernel guest presenter sends `xdg_toplevel.set_fullscreen` BEFORE its
   first empty `wl_surface.commit` (`core/dev/dev_gpu_wl.c:517-520`);
   ps5wl now defers configure until the role's initial commit. A real
   Wayland host client sends the exact order and verifies a fullscreen
   configure, presentation and pointer protocols without an assert.
   Ps5Core/Ps5Mem audited the controller `process_exit` handler: on app
   death with BIND+DONATE the core should DEAD/HALT and return the donation
   table before native direct-memory release; D3/D2/D4 console runs cover
   pre-BOOT, running and signal-killed donors. Main accepts this source
   audit before the corrected run on a fresh g18 resident loader.
   That g18 run passed BOOT and post-exit cleanup as recorded above; the
   cause of g17's network loss remains unknown. The random clone
   mismatches ceased with serialized kernel copies, consistent with
   SDK pipe contention but not proof of a particular concurrent writer.
   Temporary clone-verifier masks and verbose attach diagnostics were
   removed from the staged production loader; they are not part of the
   subsequent KLEAVES ladder installers.

2. **Input-free PS5 B17, no LKL core required: passed**.
   `build/ps5/session-elfs/ps5wl-install-nosession-b17-bounded90.elf`
   ran through the launcher/hbldr on native RADV. The completed scanout
   `build/ps5/evidence/winevenus/b17-dmabuf.png` shows painted dma-buf pixels
   red-left/green-right. Initial client TCP 9681 closed before log capture;
   no feedback verdict was inferred from the PNG. The console-tested painted
   probe SHA256 was
   `8402d040848cd1b111f653799cc167560d4596729ddc0e43c8a72f3cf976edf8`.
   The later feedback-only source change rebuilt its local ELF without rerunning
   the passed pixels.
   The focused `build/ps5/clients/tests/ps5wl-dmabuf-feedback.elf` subsequently logged
   v4 feedback with `main_device=0xe280 target_device=0xe280`, 31 LINEAR
   formats (ARGB/XRGB both present), all three `negative-ok` rejections and
   `RESULT feedback-only failures=0` on TCP 9684:
   `build/ps5/evidence/winevenus/b17-feedback-client.log`. Separately,
   `build/ps5/clients/tests/ps5wl-gamescope-protocols.elf` logged all three
   required globals, `wp_presentation` feedback `presented`, accepted
   relative-pointer/lock/unlock/confine requests, and `RESULT failures=0`;
   capture: `build/ps5/evidence/winevenus/b17-protocols.png`. Its explicit
   `pointer motion not tested` qualification remains binding. The continuously
   captured `build/ps5/evidence/winevenus/b17-feedback-compositor.log`
   (lines 5669–5700) records the 90-second timeout, VideoOut release after
   5395 flips, clean shutdown and exit status 0. This tests native RADV's
   S2 feedback, painted pixels and gamescope-required globals/requests,
   **not** nested gamescope/Proton rendering or physical pointer motion.

**Needs user, not scheduled for autonomous console runs:** physical DualSense/
keyboard Quit-prompt confirm/cancel and focused-demo key routing, and real
pointer motion under lock/confine. The production PS5 compositor deliberately
does not expose virtual-keyboard or virtual-pointer injection globals; host
headless tests cover the injected path, not these hardware-input rows.

For the opt-in m3br performance investigation, a separate stock-derived
benchmark guest image (`/data/lkl/bench-root.img`) carries two one-shot
systemd timers at 5 and 60 minutes. Their guest C benchmark records
`getpid`, pipe round trips, `mmap`/touch/`munmap` across 16 KiB–4 MiB,
fork/exec, and two-thread futex round trips in `/var/log/ps5wl-bench.log`.
It does not replace or configure the user's `/data/lkl/root.img`.
For sustained-load profiling, run the tracked `tools/kubuntu-image/build-stock.sh`
followed by `tools/kubuntu-image/build-bench.sh --variant load-x11`, which
derives a separate 12 GiB image from stock with benchmark-only Plasma X11 autologin
and local-APT/compile/copy plus Firefox/glxgears/vkcube workloads. The root
service and desktop autostart timestamp each action in the benchmark follower
log. `tools/kubuntu-image/build-bench.sh --variant load-wayland` instead builds
a **distinct** Wayland-session variant, installing Ubuntu's official
`plasma-workspace-wayland` package and
SDDM `plasmawayland.desktop` autologin in that benchmark image only. The
Kubuntu 24.04.4 live ISO manifest does not include that optional package;
neither the user's root image nor its distro settings change.
Build its profiled installer with `PROFILE_BENCH_ROOT=1` and
`PROFILE_BENCH_IMAGE=/data/lkl/bench-root.load.wayland.img`; the normal profiling
installer still defaults to `/data/lkl/bench-root.img`. Upload each compact
12 GiB image under a distinct staging path with one linear STOR; multi-span
REST+STOR truncates files on the PS5 FTP server. Require the full logical
on-console SHA-256 match (not FTP SIZE or a prefix hash) before the atomic
rename. Only a deliberate 256 GiB extension uses the single final tail byte.

Each benchmark image also contains `ps5wl-syslat`, a single-threaded 100,000
sample-per-operation syscall benchmark. It uses `rdtsc`/`rdtscp` to print one
bounded `syslat` line per operation with p50, p99 and mean cycles: raw `getpid`,
a one-byte pipe write/read pair, `FUTEX_WAKE_PRIVATE` without a waiter, raw
`SYS_clock_gettime`, and a 16 KiB `mmap`/`munmap` pair. In load variants, the
idle one-shot finishes before display manager or sustained load starts; another
one-shot runs 60 seconds after the load service starts. Both append to
`/var/log/ps5wl-bench.log`, already relayed by the guest profiler follower.
The identical x86-64 ELF also serves as the native Linux and FreeBSD-tier LKL
reference; only the benchmark image carries the automatic services.
The benchmark-only minute timer also logs one bounded `bench_softrender` line
per guest process with `llvmpipe-*`/lavapipe threads or `swrast_dri.so`,
`kms_swrast_dri.so`, or `libvulkan_lvp.so` mapped; the summary line reports
the number scanned and found so an empty census is distinguishable from a
missing sampler. Software rendering is a defect, not a benchmark setting.
Stock PS5 guest sessions independently run a read-only `/proc` census through
the native CONSOLE follower once per minute. `guest-soft-render pid=...` names
each process with those same software drivers/threads; `guest-soft-render
summary scanned=... offenders=...` prints even when no offender was found.
The stock guest image and its environment are unchanged.
After a real SDDM user login and at least one presented guest frame, if the scanout frame counter stays flat for five one-second polls while guest
GPU requests keep rising since the last frame (the guest asks for work and nothing reaches the screen; an idle desktop, with both flat, never
qualifies), ps5wl takes a bounded read-only `/proc` snapshot of the X and Wayland servers, KWin, Plasma, Steam, Wine and the game (`Xorg`,
`kwin_x11`, `kwin_wayland`, `Xwayland`, `plasmashell`, `steam`, `wine*`, `*Shipping*`, ...): state, wait channel and syscall of the process and
of every one of its threads (at most 96), the first four kernel-stack lines, plus up to 16 D-state tasks.
`guest-gpu-stall summary matched=... threads=...` distinguishes no matching processes
from missing diagnostics. It repeats no faster than once per 60 seconds while
the stall lasts, and re-arms when a frame is presented. No SysRq writes are issued.
`guest-soft-render summary ... awk_rc=N` carries the scan's own exit status: the scan builds its path list in the shell with every operand tested
readable and the awk reads each file itself, so a thread that exits mid-scan costs one skipped file (mawk aborted the whole run, `scanned=0`).

The periodic guest sampler (`guest-sample /proc/...` every ten seconds) reads `/proc/stat` in full (`cpu=`, per-cpu `cpuN=user,system,idle`,
`ctxt`, `btime`, `processes`, `procs_running`, `procs_blocked`, `intr`/`softirq` totals) and `/proc/vmstat` with `pswpin`/`pswpout`, `oom_kill`
and the dirty counters and thresholds. The guest scripts live in `src/guest_sampler.h`; `tests/guest-sampler.sh` runs each of them with mawk
and busybox awk against a synthetic `/proc` and `/sys` (`meson test guest-sampler`).

Per-process guest memory (`guest-procmem`, every 20 seconds, one read-only process, `GS_PROCMEM_SH`): `guest-procmem total procs=N rss=... anon=... file=... shmem=...
swap=...` (kB, summed over every process with a `VmRSS` or `VmSwap`), `guest-procmem proc pid=... comm=... anon=... shmem=... file=... swap=...` for the eight
processes holding the most anonymous memory plus swap, and `guest-procmem group comm=... n=... anon=... shmem=... swap=...` for the six process names doing so summed
(Wine renames its processes after the exe). The periodic sampler's meminfo line also carries `MemTotal`, `Buffers`, `Mapped`, `SReclaimable`, `Percpu`,
`VmallocUsed`, `Unevictable`, `SwapTotal`, `SwapFree`, `SwapCached`, so kernel memory outside slab and page tables is visible. Before this scan the deep census's `top pid=`
lines were the only per-process memory the logs carried, and the line budget cut them from every census after the first.

Deep snapshot (metrics plan section 4). A trigger (T1 above; T2 the main-loop heartbeat stalled, from the watchdog; T3 the core's own
`ps5: trail a: ... deep=<id>/<mask>` dump; T4 memory PSI full avg10 >= 1, an allocstall delta >= 20 per sample or MemFree < 32 MiB with direct
reclaim rising; T5 io PSI some avg10 >= 10; T6 `procs_blocked >= 8` in two samples; T7 the journal markers `main thread was hanging`,
`Key repeat discarded`, `Out of memory: Killed`) starts a capture on its own detached thread, once per 60 s per class, three per class per
boot, one at a time (`src/deep_trigger.h`, `meson test deep-trigger`). It logs, tagged `deep id=N reason=...:`, the core STATE, the guest task
census (blocked tasks first, up to 400 lines), the lease of every CPU, the core thread table, `SNAP_EXT_USER` and `SNAP_PERF` counters, the
process's fd census and allocator, the last minute of guest-sample lines, the last `blk hostwait`/`blkdiag` lines and the last eight frontend
beacons; then spawns one guest process (`GS_DEEP_SH`) whose at most 300 lines (threads in D state and of the six largest processes with
state/wchan/syscall/stack, blocking write/fsync fds resolved to paths, fd types, block-layer inflight and debugfs, virtio-gpu irq fence, kwin's
poll array, futex groups, cgroup PSI) return as `<6>ps5: deep id=N ...` through `/dev/kmsg` and the core's text ring.

Frontend beacon (`src/fe_beacon.c`, the watchdog thread, no lock and no ctl call): one `fe: beacon seq= up_ms= rss_kb= vsz_kb= thr= flex_avail=
diag_skipped= hb_age_ms= win= win_off_ms= ring_head= lost_lines= stderr_lines= stderr_bytes= ctl_inflight=` line per second, so the last state before
an unclean end does not depend on the diagnostics worker. Every second also `fe: prt` and `fe: gpuq` from Mesa's `ps5wl_radv_prt_state` and
`ps5wl_radv_queue_state`; every fifth second `fe: beacon-map` (direct memory), `fe: sce`, `fe: obj` (`ps5wl_radv_sce_state`,
`ps5wl_radv_obj_state`), `fe: flip`, `fe: ctl op=... n err us_sum us_max` (every core ctl call; `session_ps5_sys.c`) and `fe: rammap` (the core's
RAMMAP reply counters and the adapter's attach/detach latency). The RADV exports are found by `dlsym` and skipped when a Mesa build has none.
`meson test fe-beacon`.

The native GPU server now admits at most 64 simultaneous vtest sockets
(including anchors and short-lived probes) and 64 active Venus contexts;
virgl contexts are per socket and destroyed before that slot is released.
Idle client threads sleep until socket input or their exact sync-wait deadline,
instead of waking every 20 ms. PS5 logs the native fd limit, per-client heap
and default thread stack at server startup and logs each connection refusal
and failed CONTEXT_INIT. The new whole-session PS5 GL verdict is pending.

The benchmark desktop relays up to 80 lines of `vulkaninfo --summary`,
one bounded `vkcube --c 60` X11 or `vkcube-wayland --c 60` Wayland probe
with `VK_LOADER_DEBUG=error,warn`, and up to 40 lines of each cycle's
isolated Vulkan stdout/stderr. The bounded probe alone enables the
benchmark-only `VK_LAYER_PS5WL_wsi_trace` explicit layer and `WAYLAND_DEBUG=client`:
its `bench_wsi` begin/end lines trace swapchain create, image acquire,
queue submit and present; up to 120 matching WSI/Wayland lines are relayed
to identify an unfinished first-present call without relaying the full socket
dump. `--wsi` is **not** accepted by Ubuntu 24.04's vkcube CLI. These debug
settings never enter the user's distro or production Linux acceptance.
Its APT load reinstalls the explicit local benchmark `.deb`, so a concurrent stock
PackageKit list refresh cannot make APT lose the package filename; brief
APT list-lock contention is reported rather than disabling PackageKit.

The profiling installer is built with `PS5WL_PROFILE=1` for the PS5
compositor, GPU server and Pulse sink, plus `PROFILE_BENCH_ROOT=1` and
`DESKTOP_SESSION=1` for its launcher; the launcher selects the separate
root and sets `PS5WL_PROFILE_GUEST=1` only in this build. Guest profiling
is compiled out of normal builds. Its guest log followers independently stream
the benchmark and trace files and, from the first post-BOOT poll, the desktop
user's own `/home/ps5bench/ps5wl-graphics.log` from its current write
position. This avoids a stopped benchmark service hiding a live desktop's
`vulkaninfo`/`vkcube` results or replaying a previous boot's results.
The GPU server separately logs the actually queried SYNC_FD external
**semaphore** import/export features and whether it advertises that extension
to Venus; its older `sync-trace bind sync_fd=` counter measures external
**fence** support, not these semaphore features. The compositor prints every
kernel ring update once per second, a 60-second typed census (top 15 blocked
groups by command, syscall and sleep stack, plus EXT_USER/PERF), and
15-second frame/scene/input-to-presentation histograms. A committed
hardware frame delayed over 100 ms starts at most one 10-second guest
tracefs capture per five minutes; the trace writer restores tracing state
on completion. Separate native gpud/Pulse summaries account for service
thread on/off-CPU time and wait reasons. These are measurements, not a
desktop acceptance setting: normal installers leave the user image and
guest profiling option untouched.

When the PS5 core starts a guest with `CLOCK_MONOTONIC` at zero, the
compositor reads the appended `LKL_SNAP_CORE.guest_clock_origin_ns` after
BOOT (waiting for its nonzero value). Only timestamps sent to Wayland
guest clients are rebased by that host monotonic origin: presentation
feedback, surface frame callbacks, and PS5 input events. Host-side flip
profiling, watchdog deadlines, and standalone compositor sessions retain
host time. An older core lacking the snapshot field is refused rather than
presenting timestamps from a different clock domain.

