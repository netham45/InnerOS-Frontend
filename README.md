# ps5_wayland

A Wayland compositor that runs on a jailbroken PlayStation 5 as a normal
foreground app, launched from a home-screen icon. The compositor composites
on the PS5 GPU (RADV, patched wlroots Vulkan renderer) straight into the
VideoOut scanout buffers. Separate client programs connect over `wl_shm`;
GPU-accelerated Vulkan clients go through a Venus GPU server embedded in the
compositor. PulseAudio 17.0 also runs inside the compositor process, listening
on TCP 4713 and `/system_tmp/pulse/native`.

Status (firmware 10.60):
- **Working on hardware:**
  - the home-screen icon launches the compositor;
  - GPU composition (pixman is a recovery fallback);
  - 1080p at 59.94 Hz;
  - keyboard, mouse and DualSense input;
  - shm clients;
  - a separate `vkcube` payload rendering on the PS5 GPU through Venus;
  - lavapipe (CPU Vulkan);
  - PulseAudio unix/TCP protocol and AudioOut API checks in the historical
    separate-server architecture (not proof of sound or the embedded cutover).
- **Not yet:**
  - embedded foreground audio accepted on console and confirmed by ear;
  - zero-copy presentation for Venus clients (they still copy into `wl_shm`);
  - LKL integration.

```mermaid
flowchart LR
  subgraph App["Foreground app (compositor)"]
    C[ps5wl: wlroots + PS5 backend<br/>VideoOut, pad/keyboard/mouse]
    G[ps5wl-gpud: virglrenderer vkr + RADV]
  end
  D[demo / simple-shm payloads] -- wl_shm --> C
  V[vkcube payload<br/>Mesa Venus] -- vtest --> G
  V -- wl_shm --> C
```

## Requirements

**Build host:**
- Linux with rootless `podman`, `python3` and `git`.
- Everything else (LLVM, meson, the PS5 payload SDK, every library) is pinned
  and built inside a container. Host packages are never used.

**Console:**
- A jailbroken PS5 running [elfldr](https://github.com/ps5-payload-dev/elfldr)
  and [Payload Manager](https://github.com/itsPLK/ps5-payload-manager) (HTTP
  port 8084). Deployment goes through Payload Manager.
- Point the tools at your console with `export PS5_HOST=<ip>`.

## Build

```sh
make ps5-app        # SDK, dependencies, Mesa (RADV + Venus), GPU server, compositor, clients, installer
```

Or use incremental targets. Prerequisite edges keep this order even under
parallel `make`: SDK and native tools, checksum-pinned Mesa Vulkan **headers
only** (needed by wlroots), PS5 dependencies, then the full Mesa/RADV build.
`make deps-ps5`, `make mesa-ps5` and `make gpud-ps5` pull their prerequisites:

```sh
make sdk
make deps-host
make mesa-headers-ps5 # pinned headers and vulkan-headers.pc, no Mesa compilation
make deps-ps5         # wayland, pixman, xkbcommon, libdrm, wlroots
make mesa-ps5         # PS5 RADV/Zink plus Venus ICD
make gpud-ps5         # hardware virgl/Zink and Venus GPU server
make pulse-ps5        # embedded static PA + native unix tone client
make compositor-ps5   # build/ps5/compositor/ps5wl
make clients-ps5      # ps5wl-demo, ps5wl-simple-shm
make vkcube-ps5       # ps5wl-vkcube-venus
make launcher         # installable launcher and compositor libraries
```

Host build, for development and CI without a console:

```sh
make deps-host compositor-host
compositor/tests/smoke.sh
```

## Install and run on the PS5

```sh
tools/ps5ctl run launcher/ps5wl-install.elf     # registers the "PS5 Wayland" icon
tools/ps5ctl logs --port 9580 --retry 30        # installer log
```

1. Select **PS5 Wayland** on the home screen. The compositor starts with the
   interactive demo.
2. To launch the GPU cube into it:

   ```sh
   tools/ps5ctl run build/ps5/vkcube-venus/ps5wl-vkcube-venus.elf
   ```

3. Exit the whole app with **Ctrl+Alt+Backspace** (or Alt+Escape), or by pressing **Options +
   Create** on the DualSense; each asks "Are you sure?" first (Enter/Cross confirm, Escape/Circle cancel).
   Escape alone closes only the focused client.

When PAD_INPUT is enabled for a Linux guest, the DualSense touchpad appears as a
two-contact virtio-input touchpad. Its click is BTN_LEFT; each new contact's
tracking ID and coordinates share one SYN_REPORT frame, and the primary contact
also updates ABS_X/Y for pointer emulation.

Logs are pulled from the console, since payloads listen on TCP:
- `tools/ps5ctl logs --port 9530` for the compositor;
- `tools/ps5ctl screenshot --port 9531 --output shot.png` for a screenshot.

The resident launcher doesn't survive a reboot. After rebooting and rerunning
the jailbreak, run the installer again (the icon itself persists).

## Audio

`make pulse-test` runs the headless compositor with embedded PulseAudio 17.0
and exercises real `pactl info` / `paplay` over unix and TCP, including shutdown
with an active stream. `make pulse-ps5` builds the static library linked into
the compositor; there is no separate server payload or audio autostart.

The native socket is `/system_tmp/pulse/native`; remote clients use
`PULSE_SERVER=tcp:<ps5>:4713` (later LKL: `tcp:10.0.2.2:4713`).
The PA sink IO thread directly owns sceAudioOut inside the foreground app:
48 kHz S16 stereo, grain 256, PA software mixing/resampling/volume. No SHM ring
or separate consumer remains. The Wayland thread never waits for audio startup
and bounds shutdown to approximately 500 ms; only the IO thread closes its port.
Host output uses the upstream null sink.

Fully instrumented PA/compositor ASan/UBSan checks passed both protocols,
early-startup shutdown and active-stream teardown. The direct-sink ownership
fixture also holds Output across the shutdown deadline before requiring
same-thread Close. This is not console sound proof: physical speaker output,
focus/rest behaviour and installed-app acceptance remain unverified for this
new embedded architecture. Historical crash/ring evidence remains in
[`probes/audio/RESULTS.md`](probes/audio/RESULTS.md).

Both listeners intentionally allow anonymous access: use a trusted LAN only.
Daemon logs: port 9639. Native `ps5wl-pacat.elf` test logs: port 9640, including
the actual negotiated SHM result. See
[`deps/pulseaudio/README.md`](deps/pulseaudio/README.md) for builds, bounded
console steps, clean `pactl exit`, and the output/lifecycle contract.

## Layout

| Path | Contents |
|---|---|
| `compositor/` | wlroots-based compositor `ps5wl`; `src/backend/ps5/` is the VideoOut/input backend |
| `gpu-server/` | `ps5wl-gpud`: Venus and hardware virgl/Zink GPU server with vtest and render-protocol front ends |
| `audio/` | PulseAudio PS5 sink, builtin modules/defaults, native tone client, host acceptance |
| `clients/` | Test clients: `demo`, `simple-shm`, and `vkcube` variants (RADV / Venus / lavapipe) |
| `launcher/` | Home-screen installer and foreground-app launcher (hbldr technique), plus the close helper |
| `common/` | `ps5log` (pull-model TCP logger) and the `ps5wl-client` helper |
| `deps/` | Pinned dependency builds (`versions.lock.json`), PS5 patches, the compat shim (`deps/ps5/shim`), Mesa, LLVM |
| `cross/` | PS5 compiler proxy (`cross/bin/prospero-clang`), meson/cmake cross files |
| `env/` | Pinned build container (`env/run`) |
| `toolchain/` | SDK installer and environment |
| `tools/ps5ctl` | Deploy/launch/log/screenshot CLI for Payload Manager |
| `probes/` | Hardware capability probes and their results |
| `docs/PS5-DEV-GUIDE.md` | Getting started on PS5 plus everything we learned about the platform |
| `PLAN.md`, `gpu-server/PLAN.md` | Design decisions and the GPU architecture |

## Notes

- PS5 code must be compiled with `cross/bin/prospero-clang`. It links a shim
  that works around broken `*_CLOEXEC` handling, `F_DUPFD_CLOEXEC` and `ppoll`
  in the console's libc. See `docs/PS5-DEV-GUIDE.md`.
- Running on a console carries real crash risk. Read the safety rules in the
  guide before experimenting.
- Third-party code keeps its own license:
  - `launcher/` includes GPL-3.0 code from elfldr/websrv (`launcher/COPYING`);
  - the compositor is derived from wlroots' tinywl (MIT);
  - `clients/` includes Weston's simple-shm (MIT);
  - parts of the backend follow ps5-payload-dev/SDL (zlib).
