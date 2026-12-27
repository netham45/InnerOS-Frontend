# InnerOS Frontend

![InnerOS Banner](https://i.imgur.com/dEPe7Hf.png)

---

## About InnerOS

[InnerOS](https://netham45.org/inneros.html) runs unmodified x86-64 Linux distributions and applications on PlayStation 5 without replacing GameOS. A modified Linux Kernel Library (LKL) provides Linux syscalls, process semantics, and memory management while GameOS handles scheduling and hardware access. Linux code executes directly on the console's x86-64 processor.

The PS5 configuration runs as a foreground game session, with a Linux desktop, graphics, audio, input, storage, and networking provided through the InnerOS components. FreeBSD is also supported as a development host. InnerOS releases are free; [Patreon](https://www.patreon.com/InnerOS) is an optional way to support development.


---

## About This Repo

**InnerOS-Frontend** provides the foreground GameOS application used for Linux display, graphics, audio, and input. It brings a Wayland compositor to the PS5 and connects Linux clients to the console's graphics and input facilities.

The frontend includes a **wlroots-based Wayland compositor**, a **Venus/virtio-GPU server** backed by the PS5 GPU, **PulseAudio**, and keyboard, mouse, and DualSense input support. The compositor handles display output through VideoOut; Vulkan applications communicate with the Venus server, while Wayland handles their window surfaces.

InnerOS supports up to four DualSense controllers, one per logged-in PS5 user. Each appears as `InnerOS Controller 1`–`4` in Linux while connected and supports independent rumble. The initial foreground user gets player 1; other users keep their slots until logout, even across controller disconnects. Light bars identify players (blue, red, green, pink); player 1 alone controls the shared touchpad and compositor shortcuts.

The repository also contains standalone display and Vulkan test clients, PS5-specific backend code, dependency builds, and tools for deploying and inspecting the frontend during development.

---

## Technical Usage

### Requirements

Use a Linux development host with `podman`, Python 3, and Git. The build scripts fetch and build the pinned PS5 toolchain and native dependencies in a container.

For PS5 testing, use a jailbroken console with [elfldr](https://github.com/ps5-payload-dev/elfldr) and [Payload Manager](https://github.com/itsPLK/ps5-payload-manager).

### Build

```sh
make ps5-app
```

To build individual components:

```sh
make compositor-ps5  # Wayland compositor and required dependencies
make gpud-ps5        # Venus/virtio-GPU server
make pulse-ps5       # PulseAudio integration
make clients-ps5     # Display/input test clients
make vkcube-ps5      # Venus Vulkan test client
```

For host-side development without a console:

```sh
make deps-host compositor-host
compositor/tests/smoke.sh
```

GitHub CI re-verifies the pinned source archives and shares the build image
and separate host/PS5 dependency snapshots in
`ghcr.io/netham45/inneros-frontend-ci-cache`. The image key includes the
authenticated apt package selection. The PS5 snapshot is taken before Core
selection; the workflow still builds the compositor against the selected
Core and checks its seal and receipts before publishing the snapshot.
Every release has two builds of the frontend: `INNEROS_PROFILE=profiled` and
`INNEROS_PROFILE=release`, which has no profiling compiled in. [`env/profile.sh`](env/profile.sh)
sets the switches of each; `INNEROS_PROFILE=release env/run ...` builds one locally.
[What a profile leaves out](https://github.com/netham45/InnerOS-Kernel/blob/master/docs/BUILD_PROFILES.md)
is listed in InnerOS-Kernel. Both have the same shader cache ids. The release build's
files have the prefix `release-` in the GitHub release.

In a profiled build the launcher passes `INNEROS_PF` at runtime as a
comma-separated list of enabled sources. Unset means all enabled; an empty
string means all disabled. Frontend sources are `comp` (compositor records),
`gpud` (server and virgl records, including lane drains), `radv` (GPU
timestamps), `venus` (optional Venus timing and PC sampling), and `hcpu`
(host CPU: one sample set per second of the compositor and core native
threads and processes, `HCPU_*` kinds `0x1400-0x140a`, taken by a
non-realtime thread at the lowest timeshare priority; start and first-set
outcomes are logged as `pf hcpu start ...` and `pf hcpu first set ...`). These map
to launcher settings `profiling.<name>` (true by default). Core sources
`core_rec`, `core_prof`, and `core_coord` use the same settings. Records are
streamed over the existing TCP log connection through fixed queues, not kept
in full-window banks. Frontend records travel as packed `pfb` lines (the core's
wire format: ULEB128 words in base64, about 40 records per line) because the
log ring holds only 256 lines; `GPUD_LOCK` folds into `GPUD_LOCK_SUMMARY` except
waits of 200 us or more and holds of 1 ms or more. Overflowing queues or stalled
subscribers lose records with totals in the window header and per-kind counts in
associated drop lines.


### Development on PS5

Set the PS5's address and use the included deployment and diagnostic tool:

```sh
export PS5_HOST=192.168.1.100
make deploy ELF=path/to/payload.elf
tools/ps5ctl logs --port 9530
```

The standalone compositor test path and home-screen installer are described in the [frontend development guide](docs/PS5-DEV-GUIDE.md) and the repository's launcher sources. For an InnerOS release, the [InnerOS-Launcher](https://github.com/netham45/InnerOS-Launcher) bundles the compatible frontend alongside the kernel and provisioner; end users do not need to deploy the test clients individually.

The compositor's Vulkan rendering path and Venus client-presentation path are separate; see [`compositor/GPU-RENDER-RESULTS.md`](compositor/GPU-RENDER-RESULTS.md) and [`gpu-server/PLAN.md`](gpu-server/PLAN.md) for implementation details.

---

## Credits

Built with [Wayland](https://wayland.freedesktop.org/), [wlroots](https://gitlab.freedesktop.org/wlroots/wlroots), [Mesa](https://mesa3d.org/), [PS5 RADV](https://github.com/ps5-payload-dev/pacbrew-repo), [virglrenderer](https://gitlab.freedesktop.org/virgl/virglrenderer), and [PulseAudio](https://www.freedesktop.org/wiki/Software/PulseAudio/).

See the component license files and source headers for third-party notices, including the PS5 RADV port, wlroots/tinywl, Weston, PS5 SDL, and launcher-derived code.

