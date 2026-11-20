# ps5wl

`ps5wl` starts from `tinywl/tinywl.c` in the locked wlroots 0.20.2 release.
The upstream MIT license and attribution are preserved in `LICENSE`. The source
retains tinywl's scene graph, xdg-shell, seat, input and move/resize handling.
Super+Tab (or DualSense Options) cycles windows; Alt+F1/Alt+Tab cycle too, except
while the Linux guest's display surface has focus (they then belong to the guest).
Alt+Escape, Super+Escape, Ctrl+Alt+Backspace and DualSense Options+Share ask to quit
(see "Guest session and Quit" below).

All builds enter the pinned rootless build container through `env/run`; Ubuntu
compiler tools, development libraries, scanner and XKB data are not used.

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
make deps-ps5
env/run python3 gpu-server/build.py ps5
make compositor-ps5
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
1920x1080. Keyboard/mouse and DualSense poll at 250 Hz. Left stick/touchpad moves
the pointer, Cross/R2 and Circle/L2 click, right stick scrolls, and Options
cycles focus. Ctrl+Alt+Backspace or Options+Create (Share) asks to quit; with the
prompt open Cross confirms and Circle cancels.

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


## Guest session and Quit

The Linux guest lives and dies with this process (docs/PS5_WAYLAND_VENUS_PULSE_PLAN.md 6.2), so the keys that used to
terminate the compositor now go through an "Are you sure?" prompt drawn by the compositor (a built-in 5x7 font; no text
library): Alt+Escape, Super+Escape, Ctrl+Alt+Backspace and DualSense Options+Share. While it is open it is modal: Enter, `y`
or Cross confirm; Escape, `n`, BackSpace or Circle cancel; every other key does nothing. SIGINT/SIGTERM are a deliberate
request from outside and skip the prompt; a second signal while the guest is powering off forces the HALT.

Confirming ends the guest session first (`src/session.c`): power button into the guest, wait up to 60 s for it to stop,
HALT whatever is left (3 s bound), return donated RAM, DETACH, then the compositor exits. Without a session the prompt
asks about exiting and Enter simply ends the compositor.

Key routing is `src/keyroute.c` (pure, table-tested). Alt+F1/Alt+Tab pass to the focused client when it is the guest's
display surface (`PS5WL_CORE_APP_ID`, default `org.lkl.display`, set by core/dev/dev_gpu_wl.c); with fewer than two
toplevels nothing is swallowed.

The ops that talk to the core are a table (`src/session.h`):
- PS5, `-Dsession=true -Dloader_src_dir=... -Dcore_abi_dir=... -Dsession_boot_c=...`: `src/session_ps5.c`
  (loader `ml_attach` + `syscall 210`). The BOOT recipe is `ps5/app/ps5wl_boot_core.c` from the lkl-kernel tree;
  it requires `core:2:prepare` first and live gpud/PulseAudio sockets in `PS5WL_SOCK_DIR`.
  Optional app-owned RAM donation uses Ps5Mem's `ps5/app/ps5wl_donate.c`, `-Ddonate_mib=N`,
  `-Ddonate_extent_mib=E`, `-Ddonate_c=<file>`. The app donates before BOOT with **`LKL_RAM_F_KLEAVES`**:
  write-back 2 MiB kernel-arena leaves removed by the core after HALT. Sony's direct-memory DMAP alias is uncached
  and must not supply RAM; old `LKL_RAM_F_LEAVES` is refused. BOOT defaults to the compiled donation size N MiB;
  an explicit native-app `PS5WL_LKL_RAM_MIB` may ask for less (never more). A donation/BOOT failure rolls back
  without starting a smaller guest. RAM_RETURN and direct-memory release follow HALT before DETACH.
  The F5 D3-f4/D2-f4 donor-crash/arena-revocation gate passed on the console;
  this permits (but does not prove) the session experiment. Build the size ladder
  as 64/16 MiB (donation/extent), 256/16, 1024/64, then 3072/256, at most
  16 extents per call. Run each rung only after its predecessor passes.
  Default PS5 builds have neither a guest session nor donation.
- Host: `src/session_cmd.c`, each op a shell command from `PS5WL_SESSION_{ATTACH,BOOT,STATE,HALT,DETACH}_CMD` (required;
  STATE exits 0 while the guest runs, 1 once it stopped) and optional `..._{DONATE,POWER,RAM_RETURN}_CMD`.

Tests (host): `meson test` (keyroute, quitprompt, session), `compositor/tests/session_ps5.sh` (the real PS5 path: session.c + session_ps5.c + the donation library + the BOOT recipe against fakes of the loader library, direct memory and the core; with and without donation; stages sources from the lkl-kernel tree, `LKL_TREE`/`ML_LIB_DIR`) and `compositor/tests/quit-session.sh` (headless compositor, keys
typed through a virtual keyboard, a fake guest: cancel, confirm, Ctrl+Alt+Backspace, SIGTERM, forced second SIGTERM, no session).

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

The session ladder is **pending**; the input-free B17 row below passed on PS5. Ps5Runner-2
owns the console lock. Launch all payloads through `~/lkl-kernel/ps5/console.py
run ABSOLUTE_ELF --name lklfb-unique-name.elf`, never through `ps5ctl run`.
Read-only `~/ps5_wayland/tools/ps5ctl screenshot --port 9531 --output
ABSOLUTE_PNG` is permitted. Capture real exits, TCP logs and completed scanout
under `build/ps5/evidence/winevenus/`; stop only receipt-identified exact PIDs.
The diagnostic compositor builds use a **PS5-only** 90-second shutdown timer,
not Linux guest configuration. Each foreground app must log `bounded hardware
validation timeout; releasing VideoOut` and `compositor clean shutdown`.

1. **First, F5-unblocked guest session 64/16**:
   `build/ps5/session-elfs/ps5wl-install-kleaves64-bounded90.elf`, then
   `launcher/ps5wl-launch-test.elf` through the installed icon/hbldr handler.
   Require the core INIT+PREPARE and `/data/lkl/root.img` beforehand; otherwise
   wait on this row and use an idle console gap for row 2. Expect installer
   `register ... rc=0x0`, `install result=0`, `ready`; compositor
   `ps5wl_donate: ... 64 MiB ...`, `LKL_CTL_RAM DONATE rc=0`,
   `session: guest booted`, then `LKL_CTL_RAM RETURN rc=0` before clean exit.
   No HALT/RAM_RETURN/DETACH errors or outstanding donation. Timer teardown
   does not emit `session: done, clean`.
   **Only after this passes**, the same steps and checks apply to bundled
   256/16, 1024/64 and 3072/256 `ps5wl-install-kleaves*-bounded90.elf`
   artifacts, stopping at the first failure. Return the console to its
   ownership-checked idle baseline between rungs.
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

