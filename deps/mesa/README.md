# PS5 RADV and Wayland shm

Sources and archive SHA-256 values are in `deps/versions.lock.json`: Mesa
26.2.0 and pacbrew-repo commit `722187f0ee246c0d7d57401c8a97de1c7f4e2ff0`.
The build verifies both archives, applies all 28 patches from that recipe in
order, then applies this directory's patches. Pacbrew explicitly labels its
PS5 patches experimental; successful compilation is not evidence of GPU
correctness.

Build in the container after the core host and PS5 sysroots exist:

```
env/run deps/mesa/build.sh tools
env/run deps/mesa/build.sh host
env/run deps/mesa/build.sh ps5
env/run clients/vkcube/build.sh host
env/run clients/vkcube/build.sh ps5
```

`tools` builds matching `mesa_clc` and `vtn_bindgen2` using the container's
LLVM 23 and its matching SPIR-V translator. `host` builds lavapipe from the
same patched Mesa source and uses only the project's host Wayland sysroot.
`ps5` uses the SDK cross toolchain and project's PS5 Wayland static libraries.
The PS5 RADV/Zink builds enable Mesa's shader cache with SHA-pinned static zlib
compression; the host-model and guest Mesa build options remain independent.
The native compositor selects a private `/data/ps5wl/cache` before initializing
gpud; it never changes a Linux guest setting. Actual cache writes and reuse on
the console still require a first-run/second-run check. The build does not
enable X11, GBM, or the VideoOut platform inside Mesa.

## Venus and lavapipe variants

```
env/run deps/mesa/build.sh host --driver venus
env/run deps/mesa/build.sh ps5 --driver venus
env/run clients/vkcube/build.sh host --driver venus
env/run clients/vkcube/build.sh ps5 --driver venus
```

Venus uses an isolated patched source tree (`build/mesa/sources/mesa-26.2.0-venus`)
and build directories `build/mesa/{host,ps5}-venus`; it never replaces RADV.
The host prefix `build/host/venus` contains `lib/libvulkan_virtio.so` and
`lib/libvulkan_lvp.so` plus their ICD manifests under `share/vulkan/icd.d`.
Use `LD_LIBRARY_PATH=$PWD/build/host/sysroot/lib` when loading these host
drivers, including from Python/ctypes; their pinned libdrm dependency lives
there, not in the container's system library directory.
Set `PS5WL_NO_EXTERNAL_FD=true` in the **server's** environment to mask
lavapipe's external memory/fence/semaphore fd and DRM-modifier extensions.
The switch is applied after capability detection and before WSI initialisation;
it leaves `VK_EXT_external_memory_host` and ordinary POSIX SHM fds available.
This is the GPU server's host stand-in, not a claim that SHM GPU imports work
on the console.

The PS5 prefix `build/ps5/venus` contains `lib/libvulkan-venus.so.1`.
It reuses pacbrew patch 0021's `vk_exports_gen.py` dispatch wrappers and symbol
map, exporting the core `vk*` API without a Vulkan loader. Its library name is
distinct from RADV; native Venus clients extract it atomically to
`/data/ps5wl/libvulkan-venus.so.1`. The driver itself defaults to the vtest
socket `/system_tmp/ps5wl-gpu-0`, overridable with `VTEST_SOCKET_NAME`; no
`VN_DEBUG=vtest` or client environment is required on PS5. DRM and VideoOut are
not compiled into this variant. All PS5 compiler/linker paths still use
`cross/bin` and its descriptor wrappers.

Source review of `vn_wsi.c:134-185` confirms that absence of the renderer's
dma-buf extension sets common WSI's software-transport flag; shaders still
execute on the server. Venus does not advertise `EXT_external_memory_host`,
so `wsi_common_wayland.c` chooses `WSI_IMAGE_TYPE_CPU` with
`WSI_WL_BUFFER_SHM_MEMCPY`, not direct client host-pointer import. Common WSI
uses an image-to-buffer blit by default, maps the host-visible buffer, waits
for completion, then copies to a real `wl_shm` pool. Existing patch 0001
already supports this path; no extra Venus WSI patch is needed. Rendering
correctness still requires the GPU server's end-to-end tests.

The independent CPU fallback is built with:

```
env/run deps/mesa/build.sh host --driver lavapipe
env/run deps/mesa/build.sh ps5 --driver lavapipe
env/run clients/vkcube/build.sh host --driver lavapipe
env/run clients/vkcube/build.sh ps5 --driver lavapipe
```

`deps/mesa/lavapipe.py` owns its isolated LLVM/Mesa configuration and installs
under `build/mesa/{host,ps5}-lavapipe/sysroot`. These clients use
`/data/ps5wl/libvulkan-lavapipe.so.1` on PS5 and need no GPU server or RADV.


## Presentation path

`0001-wayland-hardware-shm.patch` binds `wl_shm` for hardware devices too,
selecting it when the compositor does not advertise linux-dmabuf. It does
**not** mark the Vulkan device as software. Instead it uses Mesa's existing
`WSI_IMAGE_TYPE_CPU` image-to-buffer transfer: GPU renders an optimal image,
GPU copies it to a host-coherent linear staging buffer, a transfer-to-host
barrier and a checked fence wait complete, then Wayland WSI copies the mapped
pixels to a real shared-memory pool and attaches its `wl_buffer`. The CPU
present fence wait is required for hardware devices too, not just lavapipe.
Hardware uses the memcpy variant deliberately: importing an arbitrary shm
mapping into the AGC winsys adds GPU-map alignment and ownership constraints
that are unnecessary for correctness. Software keeps upstream host-import
behavior. Shm allocation failure is returned, not asserted or presented.

The PS5 driver follows pacbrew's shared `libvulkan.so.1` model and exports
Vulkan entrypoints itself; no Vulkan loader is needed. Each payload embeds
the driver and extracts it to `/data/ps5wl/libvulkan.so.1` before the
SDK rtld opens it. A per-process temporary file is atomically renamed over
the installed path, so another running client keeps its mapped inode intact.
This keeps deployment a single ELF while retaining the recipe's shared-library
ABI. Concurrent Vulkan clients must be built from the same tree.

The generated PS5 cross file selects `cross/bin/prospero-clang{,++}`.
These proxies inject the common descriptor-compatibility archive into the
shared-driver link as well as payload links. Mesa's FreeBSD anonymous-shm
and descriptor-duplication paths rely on those wrappers; do not substitute
the raw SDK compiler or add separate per-call-site flag workarounds.
PS5 driver configuration fingerprints the cross/native files, compiler proxy,
public-loader binding list and injected compatibility archive after bootstrapping it. A changed or absent
signature wipes Meson's cached compiler identity before rebuilding RADV,
Venus or lavapipe; ordinary `--reconfigure` alone cannot track libraries
injected by a compiler proxy.

`0002-wayland-without-videoout.patch` disables pacbrew's otherwise
unconditional VideoOut WSI when Wayland is selected and removes its system
module dependency. The driver and payloads do not link SceVideoOut.
`0005-ps5-public-runtime-bindings.patch` keeps the canonical public SDK loader
and executable-memory entries global in the PS5 version script. A linker
dynamic list cannot undo `local:*` visibility; without this map change, the
actual Venus/RADV ICD can still call its uninitialized private SDK wrappers
even when a small unversioned shared-object regression passes.
Audit the final driver, including its real version script, with:

```sh
env/run python3 deps/mesa/tests/public-runtime-bindings.py venus
env/run python3 deps/mesa/tests/public-runtime-bindings.py radv
env/run python3 deps/mesa/tests/public-runtime-bindings.py lavapipe
```

`0003-ps5-allocation-diagnostics.patch` reports the failed BO size, alignment,
flags and the existing native direct-memory error string.
`0004-ps5-allocation-heap-diagnostics.patch` reports failed allocation type,
heap size and tracked overallocation state, including failures before any BO
call. The client captures stderr in a per-process file and includes its tail
in the pull log on a fatal assertion. This also captures Mesa errors when
its `MESA_LOG_FILE` credential check would reject a separate destination;
neither error nor assertion is suppressed.
`0010-ps5-userptr-grant-result.patch` logs the address, size and native SDK
`sceKernelMprotect` result when GPU access to imported host-pointer memory is
denied; the original Vulkan error return is unchanged.

## PS5 Venus external semaphore payload

The PS5 RADV winsys has no Linux `sync_file` device. `0006-ps5-venus-syncfd.patch`
adds a real process-local, pollable semaphore payload to its `vk_sync` type:
an exported socket becomes readable when the snapshotted GPU queue sequence
finishes; importing a payload makes subsequent GPU submissions wait for it.
An already-signaled export is fd `-1`, as Vulkan requires. The completion worker
sleeps between checks and stops on driver unload; closing a reader cancels its
pending export. `VK_KHR_external_semaphore_fd` and SYNC_FD import/export are
advertised only with those callbacks. External memory and fence fds remain
disabled: neither DMA-BUF nor Linux `sync_file` ioctls are claimed.
`0009-ps5-syncfd-deferred-export.patch` avoids an infinite host vkr/RADV
wait if a binary sync-file export reaches the renderer before its signal
submission. The export returns an unreadable socket immediately; a separate
ticket survives Vulkan's reset of the source semaphore. On subsequent queue
signal, the completion worker binds the ticket to that submission's GPU
marker (or an imported fd) and signals the socket only after completion.
Destroying the source cancels an unsignaled ticket; an abandoned reader
releases the worker reference. An export still waiting for submission after
two seconds logs its timestamp and ticket without blocking the submitting
thread. A never-submitted signal leaves its payload unsignaled rather than
inventing GPU completion. No distro-side settings or alternate ICD are used.

The GPU server's vkr code exports semaphore fds for capability checks and
closes them within the renderer process; this payload does not cross the guest
transport. The transport's host tests run with
`env/run clang -std=c11 -pthread deps/mesa/ps5_syncfd.c
deps/mesa/tests/ps5_syncfd.c -o build/host/ps5-syncfd-unit &&
build/host/ps5-syncfd-unit`. This is a prerequisite for testing guest Venus
swapchain availability on the PS5, not proof that a real console frame presents.

Hardware and host acceptance results belong in `clients/vkcube/README.md`;
none are implied by this design description.

## PS5 sparse PRT residency

`0062-ps5-radv-sparse-binding.patch` supplies fixed-address sparse binds and
the host-model alias regression. On PS5, `0063-ps5-radv-hw-prt.patch` resolves
`sceKernelSetPrtAperture` at device creation without invoking it. On first
sparse VA allocation it tries a 192 GiB range at `0x1000000000` using the
retail reservation flag `0x80` and 16 KiB alignment. If the process already
occupies that range, it tries progressively smaller disjoint ranges, to a
minimum of 16 GiB, before configuring aperture zero. The reserved span never
overlaps the ordinary BO allocator. `0064-ps5-radv-prt-aperture-sparse-residency.patch`
allocates sparse buffer and image VA inside that aperture. Failed setup or
mapping poisons the sparse path; ordinary Vulkan never initializes it.

Inside the aperture the kernel installs hardware PRT PTEs (bit 51, zero
physical address). Nonresident reads return zero, writes are discarded and
shader residency queries report nonresidency. Binds map type-12 direct memory
with `MAP_FIXED` and GPU/CPU protection `0xf3`, in 16 KiB-aligned pieces.
Unbinds `sceKernelMunmap` the bound span; the GPU page-table removal path
restores PRT PTEs when that VA lies inside the configured aperture. The
virtual reservation is immediately re-established at the same address to
prevent unrelated mappings claiming the freed VA. Failure retains the
allocation and loses the queue rather than reusing an uncertain mapping.

RADV CPU-waits for sparse-submit wait semaphores before changing any mapping
and signals that submission's semaphores/fence only after the change. Every
RADV queue shares one process-wide AGC submission timeline. A new bind into
nonresident PRT pages does not drain earlier GPU work; an unbind or replacement
waits for the sequence submitted when it begins. GPU completion waits release
the AGC submit lock so a later submission can provide a GPU-side signal.
Opaque image binds use linear resource offsets; per-tile binds use RADV's
surface PRT level, pitch and tile offsets to select GPU VA.

PRT diagnostics stream through `radv/ps5: PRT aperture` console lines:
failures show VA, length, return code, and physical/protection values when
available (unbind reports the known PRT mapping protection, but no physical address).
A first-bind summary and changed-only summaries at most every five seconds
show bind/unbind attempts, successes and failures, sparse
create/destroy counts, allocated sparse VA, resident bytes, and sparse-bind
wait count, total and maximum duration in milliseconds. The host-model sparse
alias test checks overlapping binds, independent resources and that a later
submission can signal a GPU wait while a sparse bind awaits completion; it
does not emulate the console's PRT PTEs.

`0074-ps5-radv-zero-block-smem-sparse-residency.patch` maps the unbound pages of an emulated-residency buffer (vkd3d-proton's reserved
buffers: storage, uniform or device-address usage) to one shared zeroed 2 MiB block instead of PRT PTEs, because GFX10 SMEM reads of a
PRT page fail. The block was GPU-read-only, so a store to a non-resident page (which Vulkan and D3D12 discard) was a GCVM "Read Only
page access" fault that halts the VMID: Borderlands 4, 1584969 ms, `0x100f5e0000` in the 4 GiB buffer at `0x1000000000`, of which
176 MiB (11 of 2853 binds) had ever been bound; the stall dump followed at 1587 s.
`0105-ps5-radv-sparse-zero-block-gpu-writable-scrubbed.patch` maps the block GPU read-write; the CPU keeps its view, and every submit calls
`ps5_prt_zero_scrub()` (`radv_ps5_prt_zero.h`), which once per 100 ms drops the CPU's lines over the block, zeroes the 4 KiB pages that are
not zero and writes them back. A read of a non-resident page returns zero again within one interval (a read in the same interval as another
page's write can see that write). The scrub logs `zero block written by the GPU pages=N` when it finds one, and the prt state line gains
`zero_scrub=<scrubs>/<dirty>/<pages>pages us_max=`; no such line after the patch means the stall had another cause. Host tests:
`deps/mesa/tests/radv-prt-zero.c` (the scrub against a model of the block) and `radv-prt-zero.py` (source rules).

The PS5 process-queue monitor polls the completion marker without taking the
submission lock. After one second without progress it reports the oldest
incomplete sequence, owning device and Venus context (or virgl), per-context
sequence progress, age, and whether that device has ever bound PRT pages.
This sparse flag is a conservative device-level proxy, not proof that the
specific command buffer referenced a sparse resource. One stall report dumps
current aperture counters and the most recent eight bind/unbind operations.

`0086-ps5-radv-stall-where-and-progress.patch` adds to that report where the GPU is in the stuck
submission and whether it still moves. RADV's flush fences form groups of consecutive references on
one slot (`stall groups ... first_open= gap_lo= gap_hi=`, one `stall group #n` line each for the last
completed group, the first one that is not, and the next): `done` means the slot is at or past the
group's last reference, `open` inside it, `not_reached` below its first. The gap is the dwords
between the last completed group's last wait and the first group that is not completed (inside an
open group, between its waits `now` and `now + 1`); `stall gap` lines tally the draws and dispatches
there by the PS/VS/GS/ES/HS/LS shaders bound at each draw (`stall gap pipe #n`), index counts,
tessellation and geometry draws (`tess_draws`, `gs_draws`), compute shaders with their grids and the
first and last six draws/dispatches. `stall progress ... verdict=` re-reads every slot with the CPU
cache line dropped and the queue's completed sequence a quarter of a second later: `progressing` is
a slow GPU, `stuck` a stopped one. The monitor repeats groups plus probe 10 s, 30 s and every 60 s
while the stall lasts and logs `GPU stall cleared after N ms` when it ends. `stall queue` and
`stall ring` print the queue at the stall (marker, TSC, ring position, tessellation ring) and
`stall ring overlaps=` counts uncompleted submissions whose words overlap the stuck ones. The first
unsatisfied-wait lead-in of 0085 pointed at a group that had completed (a slot past a reference
fails `==`); it now ends at the gap's end. Decoder test: `deps/mesa/tests/radv-stall-dump.c`.

`0088-ps5-radv-stall-dump-shader-registers.patch` fixes the shader addresses of that report. The
decoder took one from a `SET_SH_REG` only when it wrote the LO and the HI register of a stage
together, but RADV writes `COMPUTE_PGM_LO` and the `SPI_SHADER_PGM_LO_*` registers alone (the HI half
is the preamble's, `address32_hi >> 8`), so every gap showed `vs=0x0 gs=0x0 es=0x0 hs=0x0 ls=0x0` and
`cs va=0x0`. Each LO/HI register and the sixteen compute user-data registers are now tracked by
themselves. The gap also prints `stall gap draw first|last` (the PS/VS/GS/ES/HS/LS shaders and the
count of the first and last draw), `stall gap dispatch first` (the dispatch that opens the gap: grid,
initiator, compute shader), `stall gap dispatch user` (the user SGPRs written before it) and
`stall gap dispatch ptr uN=... addr= w0 w1 w2 w3` (each SGPR read as the low half of a 32-bit pointer,
`address32_hi << 32 | SGPR`, and the first four dwords there).

`0092-ps5-radv-stall-dump-bo-history.patch` makes the stall dump name the buffer behind a stuck pointer.
RADV hands a buffer address to a compute shader as two user SGPRs, so adjacent registers whose high one
is 1..0xff are read as one 64-bit address (`stall gap dispatch va uK/uK+1= span= bo=<start>+<size> off=
alloc_seq=`, or `bo=untracked`; the register after the pair, below 64 MiB, is the byte extent behind
it: a buffer fill's last offset). The winsys keeps a ring of the last 1024 destroyed buffers
(`radv_ps5_bofree_*`: when RADV destroyed each, the submitted and completed sequences then, the
sequence its memory release waits for, when the memory went back), and the dump lists destroyed
buffers overlapping each pointer (`stall gap dispatch freed ... waits_for_stuck= uaf=`; `uaf=1`: the
memory was released while the completed sequence was below the stuck submission's). `stall bofree`
prints the ring and the deferred queue; `ps5wl_radv_stall_active()` says whether a stall dump is
outstanding. The patch also puts the drain (CS, PS and VS partial flushes, `PFP_SYNC_ME`) in front of the
submission's completion `RELEASE_MEM`: the bottom-of-pipe event does not wait for compute waves, and the
marker retires the submission's fences, buffers and ring words.

`0094-ps5-radv-freed-va-dummy-backing.patch` and `0095-ps5-radv-live-buffer-slack-dummy-backing.patch` answer a GPU access to an
unmapped device-memory page the way Linux amdgpu does (its default dummy page) instead of the console's permanent GCVM
protection fault. 0094 backs the granules of freed buffers with one shared 2 MiB direct-memory block; 0095 backs the slack of
live ones, the bytes between a buffer's end and the end of its last 2 MiB granule (collect-pf95b: SotTR reads granule+0xFF000 of a
704 KiB texture allocation; every allocation path keeps the application's size, so the read is the application's). The ledger is
`radv_ps5_dummy_slack.h` (host test `deps/mesa/tests/radv-dummy-slack.c`); the slack is dropped before a release or a placement
touches its granules, and the stall dump prints `stall dummy slack maps= live=KiB drops= failures=`.

`0099-ps5-radv-stall-dump-gap-shader-code-and-user-memory.patch` makes the stall dump enough to identify the compute shader a wave dump
names and to compare what the GPU read with what the CPU holds. For each of the first four compute shaders of the gap it prints
`stall gap cs #N code va= off= <64 bytes hex>` (the first 2 KiB of the code: the bytes a RADV shader-cache entry holds after its statistics
block, so a cache copy can be searched for them), and the user data of the first dispatch of every shader after the first as the lines
the first dispatch already had, labelled `stall gap cs#N dispatch ...`. Behind each 64-bit address pair of a dispatch's user data (two
pairs per dispatch) it prints `stall gap [cs#N ]dispatch mem uK/uK+1 va= off= <64 bytes hex>`: 256 bytes as the CPU reads them (or `not in
winsys memory`). Host test: `deps/mesa/tests/radv-stall-dump.c`.

The shaders a stuck wave runs are not the shaders the stall dump shows (collect-pf95b BL4, 1901 s: 21 compute waves at PCs 0x2f1098914 .. 0x2f10e5720, the dump's
gap shaders at 0x2f1db....). The compositor (`compositor/src/session_ps5.c` `core_gpuhang_pc_code`, `gpuhang_pc.h`) therefore watches the core's capture lines
(`ps5: gpuhang regs n=` starts a capture, `ps5: gpuhang wave ... pc=0x` is one wave) and, for each PC not covered by an earlier window of the same capture (at most
eight), copies 0x400 bytes (256-byte blocks, starting 0x100 below the PC's block; unmapped blocks are skipped or end the copy) out of the RADV arena it is mapped
in and logs `pf core gc pc=0x<pc> window=0x<base>+0x<len> hang=<n> dwords= lines= of 88 dwords each`, then `pf core gc pc +<dword> <hex>...` lines, for offline
disassembly (gfx1030). Host tests: `compositor/tests/gpuhang-pc.c`, `gpuhang-pc-sink.py`.

`0100-ps5-radv-engine-zero-vram-and-zeroed-descriptor-pools.patch` applies in code the engine workarounds that Mesa's
`00-radv-defaults.conf` carries (see `0102` below: the premise that the console build loses them was wrong, Mesa 26.2 compiles them in): the build is configured with `-Dxmlconfig=disabled`, and the 0100 text said driconf never matches an engine
or application block. The conf file sets `vk_zero_vram` for engines `vkd3d`, `^UnrealEngine` and `Quantic Dream Engine` (D3D12 hands out
zeroed memory and vkd3d-proton leaves that to the driver; amdgpu's kernel zeroes VRAM, the console's direct memory arrives with old contents),
and `radv_instance.c` now sets it for them (`winsys/ps5/radv_ps5_drirc.h`), logging `radv/ps5: drirc engine= app= zero_vram=` once per
instance. The descriptor pool's buffer is always created zeroed on the console. Host test: `deps/mesa/tests/radv-ps5-drirc.c`.

`0102-ps5-radv-drirc-static-table-is-live-log-which-set-zero-vram.patch` corrects 0100. Mesa 26.2 builds `driconf_static.h` from the conf files of the
enabled drivers (`util/driconf_static.py`: `00-mesa-defaults.conf`, `00-radv-defaults.conf`, `00-zink-defaults.conf`, ...) and `xmlconfig.c` parses it
when xmlconfig is off, so the engine and application-name blocks do apply on the console: the Venus guest passes `VkApplicationInfo` through, vkr copies
it whole into `vkCreateInstance`, and RADV matches it (engine `vkd3d` -> `vk_zero_vram`, `radv_disable_trunc_coord`, ...; `DXVK`; `mesa zink`;
`ShadowOfTheTomb` and `SOTTR.exe` by application name). What the table cannot match are rules keyed by `executable`, which sees the host process (the
compositor), never the guest program; none of them names a title run here. The 0100 guard stays, and the startup line now reads
`radv/ps5: drirc engine= app= zero_vram= driconf=`, `driconf` being what the static table set. Host tests: `deps/mesa/tests/radv-ps5-driconf-static.py`
(the generated table, with mutants) and `radv-ps5-drirc.c`.

Kernel 10.60, file offset plus `0xffffffff80860000`: the aperture setter at
`0x9e8cb0` accepts selector 0–3 and rejects VA/size misaligned to 8 KiB at
`0x9e93b0`; full 2 MiB chunks receive PRT entry `0xc8000000000486` at
`0x9e8f99`, while partial chunks use 64 KiB fragments and 4 KiB leaf PTEs
(`0x9e90d8`). The GPU unmap path restores PRT entries for aperture addresses
at `0x9f4fcc` and `0x9f5153`. GoW uses reservation
`(0x1000000000, 0x7600000000, 0x80, 0x4000)` at `0x9bd06` and configures
aperture 0 at `0x9bd8b`; its 2 MiB type-12 fixed map uses `0xf3` at `0x287f6e`.
The disjoint aperture can be 16–192 GiB without overlapping ordinary RADV BO VA.
The physical-device sparse VA limit is conservatively advertised as 16 GiB
before lazy aperture setup, even when the final reserved aperture is larger.
The host aperture model is `gpu-server/probes/prt_aperture_host_test.c`.
`deps/mesa/tests/radv-sparse-binding.c` checks host aliases, not GPU PRT.

Temporary sparse images used by `vkGetDeviceImageMemoryRequirements` compute
layout and alignment without reserving GPU VA. If layout creation fails, the
void requirements query zeros its result instead of using an invalid image
handle; buffer requirements compute directly and allocate no temporary BO.

## PS5 suspend points (patch 0087)

What the kernel needs of a graphics process, read from `kernel_1060.bin` (offsets are file offsets of that image; the same convention as
the sparse PRT notes above). Anything marked inference is not read from code.

- **There is one graphics ring, owned by one process at a time.** Every graphics ioctl (`gc_ioctl_internal`, `0x734280`, which calls
  `0x37c3f0` then `own_gfx_ring`, `0x90ce40`) takes it. A process that finds another one the owner sleeps `GCOW`, ten seconds a try
  (`0x90cfa7`..`0x90cfdb`, "The other pcocess(%d) uses gfx, and current(%d) sleeps", "own_gfx_ring timeout pid=%d" at `0x90cfe7`), and a
  timeout returns the error from the ioctl. The owner gives the ring up in one place, the suspend point ioctl (`0xc93890` ->
  `0x90d0c0`); the process-suspend code (`0x37cd20`) is the only other. The one that takes it over waits at most 200 ms for the previous
  owner's last suspend point (`0x90d05c` -> `0x68e080`, 200 = `0xc8`) and logs "[T-006][Violation] Agc: GPU failed to finish the works
  within 200 ms after suspendPoint" (`0x17147e0`, `0x68e3e4`) when it is not there.
- **`submitDone` of an AGC process is `sceAgcSuspendPoint`.** The 45-second watchdog (`0xa89950`, every 5 s, nine misses) picks
  its word by the context's generation (`ctx+0x35c`): "`suspendPoint()` is not called for 45 seconds" (with "(suspendPoint is waiting
  for previous)" while the call sleeps, `ctx+0x320`) at generation 2 and over, "`submitDone()` ..." below it, then raises a GPU
  exception against the process (`0x738f50`, `0x447130`). It is the ioctl `0xc93890` (from `gc_ioctl_internal` at `0x734a79`; the
  `AndCheckStatus` variant at `0x734d34` returns the status word). It is an ioctl of the GPU device, not a packet the title writes into its
  DCB. Each graphics submission ioctl marks the process "owes a suspend point" (`0x37f0a0`, `ctx+0x2c4 = 1`, from `0x734917` and
  three more) and a suspend point clears it (`0x37f170`): a title that calls it once a frame owes one for at most a frame; a
  winsys that submits work of any size at any time keeps nothing owed by making one after every submission.
- **What the call does, in order:** sleeps until the GPU has reached the suspend point before it (`0x68e080` with `softc+0x41330` = 0, a
  sleep without a timeout, `GSP`, woken by `handle_suspendpoint_interrupt`, `0x737da0`; `0x68e250` compares `ctx+0x408` with the label
  the marker wrote); writes a new marker into the ring after everything submitted so far (`0x68df90` -> `gc_pm4_suspend_point_marker`,
  `0xbf7220`: a `COND_EXEC` and a `RELEASE_MEM` of the sequence number); accepts a pending suspend request of the process
  (`ctx+0x1a4 = 1`); gives the ring up. The marker sits between two AGC submissions, never inside one, and no packet of the
  title's own makes the GPU suspendable (the PM4 stream has no suspend point; the CWSR path `0xc10880` only covers async compute
  waves, "some acqs are suspended in the middle of shader").
- **A suspend of the process** (`process_suspend_phase1_gc`, `0x3099c0`) sets `ctx+0x198` and zeroes the retry counter at `gc softc+0x4116c`
  (`0x37cfe0` for Gnm, `0xc93bb0` for AGC), then calls the check through the ops the context's generation picks (`0x37f560` stores
  them at `0x3325cf8`..`0x3325d18`: generation 2 and over uses `0xc93c30`, below it `0x37d0e0`) every time round, `0x579` = 1401 times:
  it is accepted at once when nothing is owed (`0x37f2c0`: `ctx+0x2c4 == 0` and no suspend point in progress), else by the suspend
  point; it completes when the marker has been reached (`0x68e050`). Out of tries it raises a GPU exception:
  "Can't suspend pid:%d by timeout. (No suspendPoint for %dsec)" (`0x1a27170`, no suspend point came, exit reason 1) or "(GFX pipe is
  busy)" (`0x1a271c0`, it came and the marker was not reached, reason 2), "(CWSR failed)". **The string "Can't suspend pid:%d.
  submitDone() is not called" at `0x37d2a1` belongs to the Gnm routine `0x37d0e0`, which an AGC context does not run**; the counter
  and the 1401 are the same. 72 s for 1401 tries is about 51 ms a try (inference: the interval is not in the code read).

What the winsys did before: `radv_ps5_submit` copied every command buffer of a `vkQueueSubmit` into one AGC submission (up to
1,048,512 words, cut only past that) and asked a kick thread for a suspend point after it; a heavy Shadow of the Tomb Raider frame is
176 Kwords to 349 Kwords, thousands of draws, in one `sceAgcDriverSubmitDcb`, with up to 4,096 submissions (and 16 MiB of ring)
allowed in flight. So the stretch the system could be kept waiting for was one whole frame, and the work behind the last suspend
point was bounded by the ring, not by the 200 ms the kernel waits. A suspend point was made (so the 45 s watchdog never fired), but
late and coarse.

What 0087 changes (constants and rule in `radv_ps5_suspend.h`):

- A submission is cut into AGC submissions of about `RADV_PS5_SUSPEND_PART_DW` (64 Kwords) at the places the GPU state is the
  preamble's (the start of a command buffer, or a `cs_split`, which a stream now asks for every 64 Kwords instead of 512 Kwords).
  Every part starts with the preamble again, as the parts of a submission past 1 Mword already did.
- After each part but the last the winsys makes a suspend point itself (`radv_ps5_suspend_point`, serialized with the kick thread's,
  because the kernel has one "suspend point in progress" flag, `0x37f240`/`0x37f280`); the last is followed by the kick thread's as
  before. The call sleeps until the GPU reached the one before it, so a submission never has more than about two parts waiting
  behind its newest suspend point, and the system can take the ring or suspend the process between parts.
- A claim used to wait for the oldest submission in flight while more than `RADV_PS5_BACKLOG_MAX_DW` (768 Kwords: two of the heaviest frames) of earlier words would
  still be waiting; since patch 0113 the feeder thread makes that wait before it hands a submission to AGC (the submitter no longer waits for it).
- The stall dump says where the submission's AGC calls are (`stall agc parts=n issued=k sp_age_ms= backlog_words=`, and `parts=k/n
  sp_age_ms=` in the rechecks), and the beacon's `gpuq` line gains `sp=n/fail/us_max` (suspend points between parts),
  `parts=split_submissions/parts/oversize_units`, `backlog=waits/us_sum/us_max`. `suspend_ms` of the submissions window now counts
  the suspend points of both callers.

A suspend point blocks its caller until the previous marker is reached; a submission with several parts therefore waits for the
GPU between its parts (for its own earlier parts). Until patch 0113 the caller was the thread in `vkQueueSubmit`, and a GPU-side wait on an
event the host sets only after `vkQueueSubmit` returns deadlocked in that wait; since 0113 the caller is the feeder thread and
`vkQueueSubmit` returns without waiting (see "PS5 software queue" below). A submission of one part, and the last part of every
submission, are followed by the kick thread's suspend point, which no thread of the submission waits for.

Console run: the core's `pf core gc` line keeps `susp=` at 0 outside a suspend (it counts tries of one request) and never near 1401;
no `agc` call longer than 10 s (`agc_ms` of the window, `agc=` `us_max` of `gpuq`, and `fail` 0); `gpuq` shows `parts` growing
only in heavy scenes, `sp` of the same order, `backlog` waits short. Host tests: `deps/mesa/tests/radv-suspend-parts.py` (the planner, the call
order against a fake AGC, the backlog rule, the wiring); none of it runs the kernel.

## PS5 self-contained parts (patch 0089)

The system keeps nothing of ours across a suspend point (`kernel_1060.bin`): `own_gfx_ring` (`0x90ce40`) and its release (`0x90d0c0`) only
swap the owner and wait for the previous owner's marker; the per-process state routine `0x733a90` runs at process create, resume, CWSR and
suspend (`0x73cc08`, `0x739e69`, `0xc10cf4`, `0x37d730`/`0xc942a1`), and the tessellation ring / `VGT_HS_OFFCHIP_PARAM` are written back
from the context (`0x733e60`) only at process start. `SetTFRing` (`0x7357b1`) and `SetHsOffchipParam` (`0x7355a3`) write those registers by
MMIO at once after polling for an idle GPU. A shipping title (Gears of War, `~/ps5_kernel/gowbins/eboot.bin`) calls `sceAgcSuspendPoint`
once at start-up (`0x5553e4`, after the one-time `SetTFRing`/`SetHsOffchipParam` at `0x555355`/`0x5553d8`) and once per frame
(`0x54c113`, `0x54c3ca`) directly after its submit routine (`0xd5ac50`: `SubmitAcb` first, the flip, a fence release at the end of the
command buffer `0x1348c70`, then one `SubmitDcb` `0xd5adf3`); it resets its register shadow at the start of every frame (`0x1347530`).
0089 makes a part the same: it starts with CS/PS/VS partial flushes, `PFP_SYNC_ME` and the `ACQUIRE_MEM` (then the full initial preamble,
as before) and every part a suspend point follows ends with the same drain and a `RELEASE_MEM` of `CACHE_FLUSH_AND_INV_TS` (GL2 written back
and invalidated, no value written; `RADV_PS5_PART_TAIL_DW`). `cs_split` also defers while a gang stream or CP DMA is live. Host test:
`deps/mesa/tests/radv-suspend-parts.py`.

## PS5 software queue, two submissions on the hardware queue (patch 0113)

The winsys let up to `RADV_PS5_MAX_IN_FLIGHT` (4096) submissions wait on the one physical queue; the only brake was the word backlog
(`RADV_PS5_BACKLOG_MAX_DW`, 768 Kwords), which many small submissions never reach, and the hang captures show it: `gpuq infl=` 10 in the
Warframe capture, 29 in earlier runs, the oldest stuck. Everything else that shares the graphics ring (the compositor's and the desktop's
work, other processes) waits behind all of them, and the CP is busy with ours that much longer. Linux does not do this: amdgpu hands a ring
through `drm_sched` at most `amdgpu_sched_hw_submission` jobs (module parameter, default 2, minimum 2) and runs the next one only when the
oldest's fence has signalled. A shipped title does the same by hand (God of War: one `sceAgcSuspendPoint` per frame right after
`SubmitDcb`, then a wait for the previous frame's label, about two frames in flight; `docs/PS5_FIRST_CORE_RUN.md` in the core repo).

`drm_sched` never blocks the submitter: a job goes into the software queue of its entity and the scheduler thread feeds the ring, so a
GPU-side wait on something the host does after submitting (an event set after `vkQueueSubmit` returns) cannot deadlock the submitter. The
first form of this patch blocked the submitter in `radv_ps5_queue_claim` at the limit, where that wait deadlocks with the third
`vkQueueSubmit`. It is now the same structure as `drm_sched`:

- `radv_ps5_cs_submit` copies the words into the ring as before, fills a job (the offsets of its parts, its stall record; since 0115 also
  the tessellation ring change it carries) and publishes it (`radv_ps5_feeder_publish`, under `submit_lock`, so in sequence order), and
  returns. It makes no AGC call and does not wait for the GPU on the count or the words in flight.
- One feeder thread (`radv_ps5_feeder_body`) makes the AGC calls in sequence order (`radv_ps5_issue_parts`: the parts, a suspend point
  between them). The rule is `radv_ps5_feed_decide` in `radv_ps5_suspend.h`: while `RADV_PS5_HW_SUBMISSION_LIMIT` (2) submissions handed
  over are incomplete, or the words behind the last suspend point would pass `RADV_PS5_BACKLOG_MAX_DW`, it asks the kick thread for the
  suspend point of what it handed over (`radv_ps5_kick_urgent_hint`: a title makes it right after its submit, and the oldest submission
  may be waiting for the kick thread's timed one, `RADV_PS5_KICK_INTERVAL_NS`) and waits for the oldest. The word backlog wait moved from
  `radv_ps5_queue_claim` into the feeder; the `backlog=waits/us_sum/us_max` counters of the `gpuq` line count the feeder's waits, and
  `infl=` counts the software queue too (published and not completed), so it can exceed 2 while the hardware holds at most 2.
- A submission that signals an exported sync-fd gets its suspend point when it has been handed over. When AGC refuses a submission the
  queue is marked lost (later submitters get `VK_ERROR_DEVICE_LOST`, as before) and the published submissions behind it are dropped,
  their tickets still taken in turn; the refusing submission's own `vkQueueSubmit` has returned `VK_SUCCESS` by then.
- The queue is shared by every device of the process (`device_refs`), so the limit is the process's, not each device's.

What can still block a submitter: nothing waits for the GPU any more, see "PS5 vkQueueSubmit never waits for the GPU" below (patch 0115;
0113 alone left the ring claim, a tessellation factor ring change and a clock read).

Throughput, in the host model of `radv-suspend-parts.c` (the submitter publishes without waiting; the feeder hands over by the rule above and
asks for the suspend point when it waits, otherwise the kick cadence applies; a GPU that runs submissions in order once a suspend point
made them visible; 1,000 submissions; makespan against an unbounded queue; the model is mine, not a measurement):

| workload | limit 2 | limit 4 | limit 29 | longest wait of a newcomer behind our queue (limit 2 / unbounded) |
|---|---|---|---|---|
| GPU-bound frames (4 ms CPU, 16 ms GPU) | +0.00% | +0.00% | +0.00% | 16 ms / 12.0 s |
| CPU-bound frames (16 ms, 4 ms), balanced (8 ms, 8 ms) | +0.00% | +0.00% | +0.00% | 0 / 0 |
| random frames (1 to 20 ms each) | +0.00% | +0.00% | +0.00% | 19.9 ms / 578 ms |
| tiny submissions (0.1 ms CPU, 0.3 ms GPU) | -0.10% | -0.23% | -0.98% | 0.3 ms / 203 ms |
| a frame of ten small submissions and one 9 ms one | -0.05% | -0.14% | +0.00% | 9.0 ms / 1,134 ms |

The software queue keeps the slack that blocking the submitter at the limit lost (+11.5% on random frames and +9% on the frame of small
submissions in the blocking form), so the limit costs nothing in the model while a newcomer waits behind at most one of our submissions
where the unbounded queue made it wait for seconds. Whether this changes what the console does to SceShellUI while a long submission
runs is not established: a single long submission (the BL4 and Warframe hangs) is one submission however many are allowed.

Host tests, `deps/mesa/tests/radv-suspend-parts.py` (it runs `radv-suspend-parts.c`, the rule and the model, and `radv-ps5-feeder.c`):
the feeder code is cut out of `radv_ps5_cs.c` and run with real threads against a fake AGC and GPU: with the first submission's GPU
work waiting for an event the host sets only after the 12th `vkQueueSubmit` returned, all 12 return, AGC holds 2 and no more, the host
sets the event and everything runs in order (a submitter blocked at the limit would not return from the third); four submitters of 1 to 4
parts each, 1,000
submissions in order, at most 2 in flight, a suspend point after every part but the last; AGC refusing the third submission marks the queue
lost, drops the rest and ends every ticket. Mutants (limit 3, no suspend point request before the wait, no limit) fail.

## PS5 vkQueueSubmit never waits for the GPU (patch 0115)

After 0113 a submitter still waited for the GPU in four places, so a GPU-side wait on a host event set after `vkQueueSubmit` returns could
deadlock it once the application had queued more than the ring holds (16 MiB, about 4 Mwords). On amdgpu a submission's IBs are
referenced from the ring by pointer, not copied into it, so the ring cannot make `vkQueueSubmit` block. AGC takes the words of each part
in one contiguous range, so they are still copied (referencing the command buffers' own memory would need indirect-buffer packets to
chain their pieces, which nothing here has run on the console); what changed is where the copy waits:

- **Ring space.** `radv_ps5_queue_place` (`submit_lock` held) claims a ring range or a buffer of its own without waiting
  (`radv_ps5_queue_claim(..., may_wait = false)` returns `would_block` when all 4096 records are in use, the range is still held by an
  unfinished submission, or no memory for a large buffer), and otherwise puts the words in host memory ("staged"). The feeder copies a
  staged submission into the ring when it hands it to AGC, and makes the claim's wait there (`may_wait = true`, lock dropped; the
  submissions before it are all handed over, so they complete). Ring ranges are given out in sequence order: a later submission holding
  a range an earlier one needs could never complete before the earlier is handed to AGC, so while any submission is staged
  (`queue->staged_pending`) every later one is too. Staged words are not bounded (the job queue of `drm_sched` is not either), so an
  application that never waits for its work grows host memory; the 4096 record limit no longer limits submissions (jobs are
  malloc'ed, not slots by sequence number).
- **Tessellation factor ring.** `sceAgcDriverSetTFRing` waits for an idle GPU, so the submitter no longer calls it. The first submission
  that needs a ring (or RADV's off-chip parameter) carries the call (`job->set_tf_ring`, `set_hs_offchip`; the queue's bookkeeping is
  updated when it is published); the feeder makes it in order, after every submission before it has completed and before it hands the
  submission over. A submission with no command stream does not trigger it any more (the next one does; it draws nothing).
- **AGC order.** The tickets (`radv_ps5_queue_agc_ticket/begin/end/quiesce`) are gone: the feeder is the only AGC caller in sequence
  order, and one mutex (`radv_ps5_agc_lock`) keeps its calls (not the suspend point, which waits for the GPU) apart from the clock read's.
- **Clock read** (`vkGetCalibratedTimestampsKHR`): it makes its AGC call at once, without a ticket behind the published submissions and
  without `submit_lock`. It still waits for its value, which the GPU writes after the (at most two) submissions it has been handed;
  amdgpu reads a register here and AGC has none, so that wait cannot go. A caller no longer waits for the software queue.
- The pf `RING_WAIT` spans of the claim are no longer emitted (it does not wait on the submitter's thread).

What can still fail a submitter: `malloc` (for staged words the submission fails with `VK_ERROR_DEVICE_LOST`, for the job the queue is also marked lost). Nothing in `vkQueueSubmit`
waits for the GPU.

Host tests (`deps/mesa/tests/radv-suspend-parts.py` cuts `radv_ps5_queue_retire`/`claim`/`place` and the feeder out of `radv_ps5_cs.c` and
runs them with real threads against a fake AGC and GPU, `radv-ps5-feeder.c`; the GPU fake checks that the words it runs are still what was
written): with the first submission's GPU work waiting for an event the host sets only after the last `vkQueueSubmit` returned, all return
and AGC holds 2 and no more, then everything runs in order, for 12 small submissions, for 20 of 1.2 MiB (24 MiB, more than the ring), for
submissions too large to share the ring, for 5,000 of 64 words (more than 4096 records); the staging rule (a submission that would fit
waits behind a staged one); the tessellation ring change (not made while an earlier submission is incomplete, made before the next is
handed over). Mutants (the claim waits, the staging rule dropped, the tessellation call without the idle wait) fail.

## PS5 sparse binds against the software queue (patch 0116)

Path, end to end (Venus `vkQueueBindSparse` → vkr → RADV): the guest's bind and submit commands are replayed in order on the ring thread
(`gpu-server/DESIGN.md`, "Join" before every `vkQueueSubmit*` and `vkQueueBindSparse`); `radv_queue_submit_bind_sparse_memory` first waits
on the CPU for the submission's wait semaphores (the work they stand for runs with the old mappings), opens the winsys's bind scope
(`sparse_bind_begin`), makes every bind (`radv_ps5_buffer_virtual_bind`: a CPU-synchronous kernel remap, `ps5_prt_bind_zero` or
`radv_ps5_vrange_bind/unbind`, in the calling thread) and closes the scope; then the signal semaphores are signalled. A submission that
depends on the bind waits (CPU, `radv_ps5_sync_wait_submitted`) for that signal before it is published. So the feeder and staging
(0113, 0115) do not reorder a bind against what depends on it: the bind is complete before the signal, the dependent submission is
published after, and the feeder hands over in publication order.

What was not exact, and is not new with the feeder: the bind scope waited once for the sequence number published when it began (a bind
that found a later one waited again). A submission published by another thread after that snapshot, while the wait was running or the
binds were made, was handed to AGC at once and could run during a remap; with a software queue of any depth the wait itself also
became longer and could be followed by more such submissions. `radv_ps5_queue_hold` (`radv_ps5_cs.c`) closes it: it registers under
`submit_lock`, waits until everything published before it and everything the feeder had already committed to hand over has
completed, and until `radv_ps5_queue_release` the feeder hands over nothing published later. Submitters are not blocked; their
submissions wait in the software queue (amdgpu orders a VM update with the jobs of the ring the same way). The bind scope is one hold,
so the 2,853 binds of a burst cost one wait for the earlier work and none more, whatever another thread publishes meanwhile; a bind
outside a scope holds for itself. Host test (`radv-suspend-parts.py`, `radv-ps5-feeder.c`): the hold does not return while an earlier
submission is stuck, the submitters publish during the wait and the hold, nothing published after the hold is handed over until the
release (the GPU sees an idle queue for the "bind"), then everything runs in order; two holds are two. Mutants (the feeder ignoring
the hold, a hold that does not wait) fail. Untested on the console: hold time while a long submission runs delays the bind exactly as
the old wait did, and a scope that is never closed would stop the feeder (`sparse_bind_end` runs on every path of
`radv_queue_submit_bind_sparse_memory` after a successful begin).

## PS5 GC 10.1 geometry-engine hang workarounds (patch 0101)

The winsys describes the console as GFX10.3 (ACO and register programming run that way) and takes the traits it measured from Mesa's GFX1013 model; those
traits (no dot product, no wave ID in TG_SIZE, no per-primitive NGG parameters, no strict vertex order, no VRS, no RB+) are Navi10's. Mesa keys Navi10's
documented hangs on the GFX10 level, so with a GFX10.3 level RADV omitted all of them: `has_ngg_fully_culled_bug` (a culling NGG workgroup that culls everything
exports nothing and the GE hangs; RADV enables NGG culling on GFX10 and GFX10.3), the late-alloc rules of `ac_compute_late_alloc` (CU2 and CU3 out of the
late-alloc CU mask, LATE_ALLOC_GS at most 64 waves), `GE_CNTL.VERT_GRP_SIZE = ES verts - 5`, no zero-count last draw in a NOT_EOP run, `has_zero_index_buffer_bug`
and `has_two_planes_iterate256_bug`. The console's graphics hangs (collect-pf95b, Warframe 20261218T082336Z, Shadow of the Tomb Raider 2965 s) leave exactly a
geometry-engine deadlock's registers: `CP_STALLED_STAT2` GFX_CNTX_NOT_AVAIL_TO_ME, SPI/SX/SC/DB/CB/GE busy, zero or two live waves, TA/TCP/RMI idle, no GCVM
fault, in streams of NGG draws only. That the console's GE has the fully-culled bug is [INFERENCE] (Mesa's rule for GFX10 and GFX1013; the console's
fixed-function traits are GFX1013's). `radeon_info::has_gfx10_ge_hang_bugs` (gfx_level == GFX10: other GPUs unchanged) now covers the three level tests, and
`radv_ps5_take_gc_10_1_3_traits` copies it and the four bug flags from the model, asserting them. The shader cache key changes (ac_compiler_info), so cached
pipelines are rebuilt once. Host test: `deps/mesa/tests/radv-ps5-gfx10-ge-hang.py` (source checks plus the real `ac_compute_late_alloc` compiled against stub
types for native GFX10, native GFX10.3 and the console). Console check: the hangs stop; `ps5: gpuhang regs mem` shows the UTCL status if one still happens.

## PS5 GFX10 silicon audit (patches 0101, 0102 and 0104)

Every `gfx_level`, `GFX10_3`, `GFX10`, family and `has_*bug` decision in `src/amd` (ac, RADV, ACO, NIR) was read for the console, which is described to
RADV as GFX10.3 while its fixed-function blocks and measured traits are GFX1013's (Navi10's). Applied, with `radeon_info::has_gfx10_ge_hang_bugs` (0101) and
`ac_compiler_info::is_gfx10_silicon` (0102; both are `gfx_level == GFX10`, so every other GPU is unchanged, and the winsys copies them from the GFX1013 model):

| Site | GFX10 behaviour now followed |
|---|---|
| `ac_nir_lower_ngg.c`, `ac_nir_lower_ngg_gs.c` (`has_ngg_fully_culled_bug`) | a fully culled NGG workgroup exports one degenerate triangle (the GE hangs on zero) |
| `ac_shader_util.c` `ac_compute_late_alloc` | CU2/CU3 out of the late-alloc CU mask, `LATE_ALLOC_GS` at most 64 |
| `radv_cmd_buffer.c` GE_CNTL, NOT_EOP multi draw | `VERT_GRP_SIZE = ES verts - 5`; no zero-count last draw |
| `radv_device.c` / `radv_cmd_buffer.c` (`has_zero_index_buffer_bug`), `ac_descriptors.c` (`has_two_planes_iterate256_bug`) | dummy index buffer for 0-size draws; DB `ITERATE_256` workaround |
| `aco_select_nir.cpp` | `s_barrier` before `GS_ALLOC_REQ` (Navi1x launches NGG waves late) |
| `aco_insert_NOPs.cpp` (two `!= GFX10` gates) | VMEMtoScalarWrite, VcmpxPermlane, VcmpxExecWAR, SMEMtoVectorWrite, LdsBranchVmemWAR hazards |
| `aco_assembler.cpp` | `fix_branches_gfx10` (branch offset 0x3f), vscnt for chained branches, no `s_inst_prefetch` ("might cause hangs") |
| `aco_ir.cpp`, `aco_form_hard_clauses.cpp`, `aco_select_nir_intrinsics.cpp` | one NSA dword, NSA images out of clauses, no NSA for BVH |
| `aco_optimizer.cpp` | negative unaligned scratch offset bug |
| `ac_nir_prerast_utils.c` | POS0 export valid mask (GFX10 skips POS0 exports with EXEC=0 and hangs) |
| `radv_queue.c` | `PA_CL_NGG_CNTL.VERTEX_REUSE_DEPTH` 0 (GFX10.3: 30) |
| `radv_shader.c` `PA_CL_VS_OUT_CNTL.VS_OUT_MISC_SIDE_BUS_ENA` (0104) | with several position exports the bit follows misc vector data only (GFX10.3: also with more than one export) |
| `ac_gpu_info.c` `has_htile_stencil_mipmap_bug` | no HTILE with stencil texturing and mipmaps |

Left as GFX10.3 on purpose: `v_fmac_legacy_f32` / `v_fma_legacy_f32` (ACO's GFX10 and GFX10.3 share one opcode table; only fused or unfused differs), VRS / mesh /
FSR / per-primitive parameters / RGB9E5 / wave ID / dot products (the traits already say none; `has_vrs`, `has_ngg_per_prim_params` ... are the model's), centroid
computation (`DB_RENDER_OVERRIDE2.CENTROID_COMPUTATION_MODE`, `PA_SC_AA_CONFIG.COVERED_CENTROID_IS_CENTER`: reserved bits on GFX10, harmless; open if centroid
interpolation ever differs), 16 waves a SIMD and the coarser VGPR granularity (only occupancy),
`min_esverts` 29 (above GFX10's 26, so satisfied), `NUM_INTERP` (equal without per-primitive inputs), `hs_offchip_param` (AGC takes the values, the formula is
the same), the VGT_REUSE_OFF tess+GS hang workaround and the PS CU mask (harmless or power only), `SX_PS_DOWNCONVERT_CONTROL` (RB+, absent), the family tests
(`NAVI21`: `has_vgt_flush_ngg_legacy_bug` taken, the VRS ones moot). Not reachable: radeonsi-only blit/clear shaders (`ac_nir_meta_cs_*`), the LLVM backend (its
`s_barrier` workaround is ACO's above). Zink keys on Vulkan capabilities and the driver id, not on `gfx_level`. Host test: `deps/mesa/tests/radv-ps5-gfx10-silicon.py`.
Whether the console's silicon has each bug is [INFERENCE] (Mesa's rule for GFX10 and GFX1013); all are cheap on silicon that does not.

### GPU hang signatures in the collector logs (collect-pf95b, hangsnaps) and what covers each

Genuine hangs are the dumps with `unchanged_ms=1500` (an earlier false one was clock skew between the sampler and the submitter, core pf102):

| Signature | Seen | Covered by |
|---|---|---|
| GCVM fault by a scalar read (CID 10 SQC data, `status=0x101431`) a few KiB behind a live buffer in its 2 MiB granule; the waves on that shader carry `TRAPSTS` MEM_VIOL + XNACK_ERROR, then every wave of the VMID is HALTed (not by us) and the CP waits for them | SotTR 682 s (`0x40f2aff000`) and 7064 s (`0x40fa2ff000`); a sparse-using game (device 22) 1956 s (`0x4004500000`); each stall follows the fault within one second | 0106 (the cause: the buffer sits at that address plus 4 GiB and its scalar loads lost address bit 32); 0094/0095 only back the slack the wrong address landed in |
| GCVM write fault (CID 8 TCP, `status=0x1c1041`, "Read Only page access") into an unbound page of the sparse aperture (`0x100f5e0000`, `sparse=1`): a store to a non-resident tile of a vkd3d reserved buffer hit the GPU-read-only zero block (176 MiB of the 4 GiB buffer ever bound) | Borderlands 4 (device 7) 1584 s, stall dump 1587 s | 0105 (the block is GPU read-write and scrubbed to zero) |
| ME blocked on `GFX_CNTX_NOT_AVAIL_TO_ME` (`CP_STALLED_STAT2` 0x10802) with GE busy and no waves or a few PS waves, SPI/SX/SC/PA/DB/CB busy, no fault, TA/TCP/RMI idle | Warframe 1492 s, SotTR 2965 s | 0101, 0102 and 0107 (Navi10 NGG/GE hang workarounds; 0107 lets the late-alloc CU mask reach the hardware); [INFERENCE] until a console run |
| ME waiting on `ME_WAITING_ON_PARTIAL_FLUSH` with hundreds of live compute waves running normally (at 847 s the HP3D pixel waves of VMID 3 starve behind them) | sparse-using games (devices 7 and 9) 484 s, 492 s, 847 s | [INFERENCE] 0106 (scalar loads from the wrong 4 GiB: the BL4 stall's RGBA8-looking dwords in s4..s15) and 0100; compute, not a graphics-pipe hang |
| Compute waves running (`STATUS` 0x10440, not HALTed) at a few PCs of one shader with the CP in `ME_WAITING_ON_PARTIAL_FLUSH`; the soft recovery kills them (hangs 1-3), then a Sony `Read Only page access` fault at `0x101e98d000` (the 4 GiB sparse buffer at `0x1000000000`) halts every wave of the VMID (`STATUS` 0x12441) and, after the kills, the CP waits with SPI busy and no waves for 200 s (`CP_STALLED_STAT2` 0x18000, `skipped: job vmid=1 live_vmids=0`) | Borderlands 4 1901-1915 s (fault line at 1911661 ms; stall dump 1912605 ms) | 0106 + 0105: the dump holds the code of the first open group's cs#2 (`0x2f0720a00`, 6068 groups): a copy loop of `buffer_load_dword` x4 and `buffer_store_dword` x4 whose trip count is an `s_buffer_load_dword` through a descriptor masked by `s_bitset0_b32 s17, 0` / `s_and_b32 s17, s21, -2` (bit 32, the control bit 0 of the old build); of the 48 halted waves printed, 11 sit at the first store (`0x2f0720b0c`) and the rest at the loads and the loop tail, all inside this shader; a count read from the wrong 4 GiB runs the loop past the resident tiles into the sparse buffer; [INFERENCE] that this is what happened on the console |

Re-check of the two graphics hangs of the third row, the `n=2` dumps (Warframe 1492 s, SotTR 2965 s). The `n=1` dumps just before them (Warframe 1490 s, SotTR 2963 s) carry `unchanged_ms=11558110321873`: the sampler's clock-skew false positives, snapshots of a running GPU, not hangs, so their waves and `EOPD_FIFO_NEEDS_SC_EOP_DONE` say nothing. No Sony fault line precedes either genuine one (none in the whole of collect-pf95b between the previous dump and each, none in the Warframe capture's tail), and no wave has the HALT bit (0x2000) in its `STATUS` (Warframe 0x8010541, 0x8010441; SotTR none live). The draw streams are NGG only (`es` set, `gs=vs=0`; Warframe 184 draws, SotTR 719, no tessellation, no dispatch), and the registers are `GFX_CNTX_NOT_AVAIL_TO_ME` with GE, SX, SPI, SC, DB and CB busy and two or no live waves. So they are not the halted-after-fault state of 0105/0106 but the fixed-function deadlock 0101, 0102, 0104, 0107 and the DB_DEBUG golden check aim at. Index buffers above 4 GiB (`0x41...` in two Warframe draws) are PM4 addresses, not scalar loads, so the 0106 bug does not reach them. That the silicon bugs 0101 covers are the cause is [INFERENCE] until a console run.

### Scan converter, binning, DB and SX state against Navi10 (patch 0111)

Audited against Mesa's GFX10 path and Sony's golden tables (`kernel_1060.bin` 0x1800860 and 0x1805000, decoded by register name): PA_SC_BINNER_CNTL_0/1 (`radv_get_binning_state`, `gfx10_init_graphics_preamble_state`: the same on GFX10 and
GFX10.3, `MAX_ALLOC_COUNT` 340 from `pc_lines` 1024 for NAVI21 and GFX1013 alike, one context and one persistent state per bin, `FLUSH_ON_BINNING_TRANSITION` 1), DB_DFSM (the GFX10 preamble writes `DB_DFSM_CONTROL`
0x028038 `PUNCHOUT_MODE` FORCE_OFF below GFX11, as on Navi10, and `DB_DFSM_CONTROL.POPS_DRAIN_PS_ON_OVERLAP` only for the Vega10/Raven POPS bug; Sony's `DB_DFSM_CONFIG.CAM_WATERMARK` 0xbb, `DB_DFSM_PRIMS_IN_FLIGHT` 0x1f and `PA_SC_BINNER_TIMEOUT_COUNTER` 0x1000 against Linux's 0x800 are config registers Mesa never touches),
out-of-order rasterization (Sony and Linux both set `PA_SC_ENHANCE.ENABLE_PA_SC_OUT_OF_ORDER`; `PA_SC_MODE_CNTL_1.OUT_OF_ORDER_PRIMITIVE_ENABLE` follows `VK_AMD_rasterization_order`, not offered since `has_out_of_order_rast` is GFX8-9 only), DB_SHADER_CONTROL
(`DUAL_QUAD_DISABLE` = `has_rbplus && !rbplus_allowed` = 1, as on Navi10; `Z_ORDER` and `CONSERVATIVE_Z_EXPORT` per shader; POPS fields as GFX10), PA_SC_MODE_CNTL_1's walk and order bits (level-independent below GFX11),
SX/CB blend (`SX_MRT*_BLEND_OPT` and `DISABLE_DUAL_QUAD` keyed on `has_rbplus`, true on Navi10 too). None conflicts with Sony's golden values or differs from Navi10's path. What does differ: Mesa's own Navi10 and GFX10.3
register-shadowing tables (`ac_shadowed_regs.c`, every register a chip has) differ in exactly two context registers, `SX_PS_DOWNCONVERT_CONTROL` (0x028750, RB+) and `PA_CL_VRS_CNTL` (0x028848, VRS), and RADV's GFX10.3 paths wrote
those two and `GE_VRS_RATE` (a uconfig register of the geometry engine) and `DB_VRS_OVERRIDE_CNTL` (0x028064, unassigned on GC 10.1) on the console because they test the level, not `has_vrs` / `rbplus_allowed`.
`0111-ps5-radv-no-gfx103-vrs-or-downconvert-registers-without-the-hardware.patch` guards them (`radv_emit_fsr_state`, `radv_emit_override_vrs_state`, EN_VRS_RATE, the preamble's `SX_PS_DOWNCONVERT_CONTROL`); GFX10.3 chips have
both features and are unchanged. Left alone: `DB_RENDER_OVERRIDE2.CENTROID_COMPUTATION_MODE`, `PA_SC_AA_CONFIG.COVERED_CENTROID_IS_CENTER` (reserved bits of registers Navi10 has, possibly implemented by the console) and the PS
CU mask `ac_gfx103_get_cu_mask_ps` (`min_good_cu_per_sa` is 8 for 36 CUs: with 0107's `spi_cu_en` the mask now reaches the hardware and PS stays off two CUs a SA, power only). Whether the unassigned-register writes had any part in the GE/SC deadlocks is
[INFERENCE] (they are in the blocks the deadlocks show busy). Host test: `deps/mesa/tests/radv-ps5-no-gfx103-vrs-regs.py`.

### GFX10.3 tests audited (patch 0112)

Every `GFX10_3` level test and `CHIP_NAVI21`..`CHIP_RAPHAEL_MENDOCINO` family test in `src/amd/vulkan`, `common` and `compiler` (212 lines in 54 files; none in `vulkan/meta`; no `>= CHIP_NAVI21` range test exists) was classified:

- **A feature the model already turns off** (`radv_ps5_take_gc_10_1_3_traits`): `has_vrs`, `rbplus_allowed`, `has_cs_wave_id` (`ac_nir_lower_intrinsics_to_args.c`), `has_ngg_per_prim_params`, `has_accelerated_dot_product`, `has_rgb9e5_color_target`
  (`radv_formats.c` and `ac_formats.c` follow it or sit behind it), `has_ps_strict_vertex_order`; `has_ngg_passthru_no_msg` and `has_image_load_dcc_bug` key on families above NAVI21, false here as on Navi10.
- **Guarded by this series**: the VRS/FSR registers and `SX_PS_DOWNCONVERT_CONTROL` (0111); the NGG hang rules, `VERTEX_REUSE_DEPTH`, NSA width, `s_inst_prefetch`, the POS0 export mask and the side bus (0101, 0102, 0104); the subgroup shader clock, which read GFX10.3's SHADER_CYCLES
  hardware register where Navi10 uses `s_memtime` (`aco_select_nir_intrinsics.cpp`, 0112).
- **Conservative values** (occupancy or allocation only, see the radeon_info table above): `max_waves_per_simd` 16, the VGPR and LDS allocation granules, `has_mad32`, `min_esverts` 29 (above GFX10's 26), `hs_offchip_param` (AGC takes the values), the pipeline-statistics query layout (14 results, the hardware writes 11).
- **Never taken on the console**: mesh and task rings and queries (`radv_queue.c`, `radv_query.c`, `radv_physical_device.c`), perf counters, SQTT/RGP/SPM/RMV, the LLVM backend, radeonsi's blit and clear shaders (`ac_nir_meta_cs_*`), DRM format modifiers and the DCN displayable-DCC rules (`ac_surface.c`: the scanout images carry
  `RADEON_SURF_DISABLE_DCC`), `radv_rra_gfx10_3.c`, GFX10.3's SADDR-less scratch (`has_flat_scratch` is false, scratch goes through buffer instructions).
- **The same on GFX10 and GFX10.3**: `<= GFX10_3` ranges, `case GFX10: case GFX10_3:` labels, asserts and the descriptor, DCC and swizzle code behind them (the only GFX10.3-specific descriptor field is the custom pitch of linear images, set when an imported pitch differs).
- **Considered and left**: the centroid reserved bits and the PS CU mask (above); `load_grid_size_from_user_sgpr` (indirect dispatches load their grid size with `PKT3_LOAD_SH_REG_INDEX`, where GFX10 reads it with scalar loads: upstream's comment says the packet is supported on GFX8+ and hangs only on compute queues, the console
  submits on the graphics ring; the BL4 1901 s stall's gap holds 594 indirect dispatches and 597 "other" packets, so one such packet each [INFERENCE]; no evidence ties it to a hang); `v_fma_legacy_f32` / `v_fmac_legacy_f32` (the same encodings as GFX10's `v_mad_legacy_f32` / `v_mac_legacy_f32`, the two differ only in fused rounding).

Host test: `deps/mesa/tests/radv-ps5-gfx103-sites.py` counts the matching lines per file against `radv-ps5-gfx103-sites.json` (so a Mesa update that adds a test fails until it is classified; `--write` regenerates the list) and checks the 0111 and 0112 guards.


## PS5 SMEM null-PRT control bit (patch 0106)

RADV works around GFX10 scalar loads from null PRT pages by splitting the VA space in two halves told apart by one address bit (`address_prt_wa_control_bit`,
which amdgpu reports); `ac_nir_fixup_smem_loads_null_prt` masks it out of every scalar load address, and `radv_write_buffer_descriptor` out of a UBO's. The pass runs on
the console (`has_smem_with_null_prt_bug`, `has_sparse` and `has_sparse_prt` are set) but nothing reported the bit, so it was 0. For `load_ssbo` (every
`s_buffer_load`: uniform buffers, uniform SSBOs) the mask is `~(1u << (control_bit - 32))` on the descriptor's high base dword: a shift by -32, which x86 takes as 0,
so address bit 32 went. The device-memory region starts at 0x4000000000 and the games hold more than 4 GiB of it (stall dumps: `0x411c4004d4`, `0x414fe00004`,
`0x4229500000`), so every uniform buffer in an odd 4 GiB (0x41..., 0x43...) was read 4 GiB lower: another buffer's bytes, or an unmapped page. [INFERENCE] The five SotTR/BL4
scalar-read faults (`0x40f2aff000`, `0x40f58ff000`, `0x40f80ff000`, `0x40fa2ff000`, `0x4004500000`) are such reads: each is in the 2 MiB slack of a small buffer, at the address a real buffer
has minus 4 GiB. The bit is now 47 (`RADV_PS5_GPU_ADDRESS_LIMIT` is `1 << 47`), above every mapped address, so the pass and the UBO mask do nothing, as on a LOW buffer
under amdgpu. Host test: `deps/mesa/tests/radv-ps5-smem-prt-control-bit.py` (the pass's two masks compiled for the bit the winsys sets and for 0). Not proved on the console:
that no live buffer sat at the faulting address plus 4 GiB is not in the logs; the stall dumps carry no buffer table for it. Console check: no `Protection fault` at `0x40...ff000`, and
`gc fault` lines stop naming slack behind a live buffer.

## PS5 radeon_info audit (patches 0106 and 0107)

`radv_ps5_fill_info` describes the console by calling `ac_fill_*` itself, so every step `ac_query_gpu_info` does on its own is a chance to be left out. Diffing the
console's `ac_print_gpu_info` (harness over the real `ac_gpu_info.c`, `radv_ps5_describe_gpu` and the GFX1013 model) and walking `ac_query_gpu_info` step by step found two
fields left behind: `address_prt_wa_control_bit` (0106) and `spi_cu_en` (0107: `set_custom_cu_en_mask` sets it to all ones and nothing ran it, so every CU_EN field the driver
programs, the late-alloc CU masks included, was written as 0, and the hardware ignores the non-compute masks once one is 0). Everything else is deliberate or harmless:

| Field | Console | GFX1013 model | Decision |
|---|---|---|---|
| `address32_hi`, `has_dedicated_vram`, `has_legacy_gs`, `has_gpu_written_ibs`, `has_perf_counters`, `has_timeline_syncobj`, `has_vm_always_valid`, `max_submitted_ibs`, sparse and VA fields | the winsys's platform values | kernel defaults | measured platform differences (comments in `radv_ps5_describe_gpu`) |
| `max_waves_per_simd` 16, `num_physical_sgprs_per_simd` 1728, `wave64_vgpr_alloc_granularity` 8, `min_wave64_vgpr_alloc` 8, `lds_alloc_granularity` 1024 | GFX10.3 | 20, 2160, 4, 4, 512 | conservative (occupancy only; coarser granules are multiples of the silicon's) |
| `has_mad32` 0 | GFX10.3 | 1 | ACO uses FMA/mul+add instead; GFX10's `v_mad_f32` is simply unused |
| `has_sqtt_auto_flush_mode_bug`, `has_taskmesh_indirect0_bug`, `has_vrs_frag_pos_z_bug`, `use_display_dcc_with_retile_blit` 1 | NAVI21 family rules | 0 | extra workarounds, or features the platform never uses (SQTT, mesh indirect, VRS; scanout images carry `RADEON_SURF_DISABLE_DCC`) |
| `l3_cache_size`, `high_va_offset/max`, `pci_rev_id`, `me/mec/pfp_fw_*`, `sqc_*`/`tcp`/`gl1c`/`gl2c` cache sizes, `pa_sc_tile_steering_override`, `num_pkrs` | 0 or NAVI21's | | only RGP and GFX6-9/GFX11 paths read them (GFX10 gets its tile steering from CLEAR_STATE) |
| `memory_bandwidth` 896 GB/s | | | the GDDR6 operations-per-clock factor doubles the console's 448 GB/s; informational only |

Host test: `deps/mesa/tests/radv-ps5-spi-cu-en.py` (the real `ac_apply_cu_en` for 0 and for all ones).

## PS5 GPU init below Mesa: what amdgpu programs, and Sony's kernel (read from kernel_1060.bin, no console run)

Mesa leans on four things amdgpu's gfx_v10_0 leaves behind: the CLEAR_STATE buffer (RADV emits CLEAR_STATE and tracks registers from its values), the golden registers, GRBM_GFX_INDEX
broadcast, and the per-VMID SH_MEM_CONFIG/SH_MEM_BASES. The Sony kernel image carries amdgpu-format copies of the first two, so they can be compared without the console:

- **CLEAR_STATE.** The `gfx10_SECT_CONTEXT_def_*` arrays of `clearstate_gfx10.h` are in the image twice. The copy at 0x180c370 (and its sections at 0x180c970, 0x180c6e0, 0x180cdb0,
  0x180cec0) is identical to Linux's. The copy at 0x171b6d0 differs only in `DB_RMI_L2_CACHE_CONTROL` (0 instead of 0x150055), which `ac_init_graphics_preamble_state` writes
  unconditionally. So CLEAR_STATE gives the defaults Mesa's tracked registers start from.
- **Golden registers.** Two tables of records (absolute dword register, segment, AND mask, OR value) at 0x1800860 and 0x1805000 are Sony's. Both are Cyan Skillfish (GC 10.1.3, the BC-250)
  lineage: CH_PIPE_STEER 0xd8d8d8d8, GL2_PIPE_STEER 0x21302130, GB_ADDR_CONFIG 0x44, DB_LAST_OF_BURST_CONFIG 0x03860210, CB_HW_CONTROL_4 0x003c8014, CP_SD_CNTL, GRBM_GFX_INDEX 0xe0000000,
  which is the model `radv_ps5_take_gc_10_1_3_traits` takes. Against Linux's `golden_settings_gc_10_0_cyan_skillfish`: different values for GE_FAST_CLKS (0x0493924f), TA_CNTL_AUX (0x01030008 /
  0x0103000a: reserved bit 3 set), UTCL1_CTRL (MH_DISABLE_REQUEST_SQUASHING instead of MH_DISABLE_RECENT_BUFFER), DB_DEBUG4 (0x04900000, Navi10's value), CGTT_SPI_CLK_CTRL, CH_VC5_ENABLE;
  Sony-only: GFX_PIPE_CONTROL.CONTEXT_SUSPEND_EN, GE_PRIV_CONTROL 0x181fe, SQ_CONFIG, SX_DEBUG_1, SPI_CONFIG_CNTL_1 0x70104, PA_SC_BINNER_TIMEOUT_COUNTER 0x1000, DB_DFSM_*; Linux-only:
  DB_DEBUG (0x20000000, FORCE_MISS_IF_NOT_INFLIGHT, a DB depth-cache setting), the clock-gating overrides, DRAM burst controls, SQ_LDS_CLK_CTRL. None of them is something Mesa programs or
  assumes; open lead: DB_DEBUG, since the SotTR 2965 s dump has DB, SC, SX and CB busy with no live waves (the register is a config register, not one a PM4 stream can safely write).
- **GC 10.1 versus 10.3 registers.** Registers in the GC 10.3 headers but not in 10.1's that Mesa writes: DB_VRS_OVERRIDE_CNTL, PA_CL_VRS_CNTL (VRS, absent on the console) and
  SX_PS_DOWNCONVERT_CONTROL (RB+): none of the three absolute addresses is a 10.1 register. Fields present only in 10.3 in registers Mesa writes (`S_<addr>_<field>` against both sh_mask
  headers): none. The ES/LS stage registers (10.1-only) are used only below GFX9-style legacy pipelines.
- **Not determinable here:** the per-VMID SH_MEM_CONFIG (Linux: 64-bit address mode, unaligned access, retry all, initial instruction prefetch 3 = 0xc018) and SH_MEM_BASES, the queue
  MQD/ring state, and the value the hardware holds for any of the above at run time (no write of 0xc018 to register 0x230d was found in the image). That needs a register read on the console.

## PS5 occlusion query regression

The PS5 RADV backport in `0043-ps5-radv-occlusion-query-eop.patch` uses
bottom-of-pipe synchronization before a `WAIT` occlusion result copy and
removes the per-backend shader spin. It keeps the real result and availability
checks. Other query types and non-PS5 drivers keep their original paths.

After a PS5 compositor build, compile the native oracle with:

```sh
env/run meson compile -C build/ps5/compositor-session ps5wl-radv-occlusion
```

Run `ps5wl-radv-occlusion` as a foreground PS5 payload with the matching
installed RADV library and a collector on TCP 9651. It refuses background
launch. The expected line is:
`PASS 2064 alternating queries, 15 pool reuses, GPU and host 32/64-bit results agree`.
The test also checks reset invalidation, nonzero pool/destination offsets and
padding. Each GPU fence wait has a three-second deadline.
With Mesa `0044`, the foreground native oracle also prints one visible and
one occluded query's raw begin/end pair for each backend, after the fence.
`enabled_mask` identifies the backends RADV sums. Check bit 63 in both words
and compare their summed difference with the host and GPU-copy counts.

The same fixture can compare the guest Venus feedback path to direct query
reads. Build with the guest Vulkan loader, then run first with stock
settings and again with `VN_PERF=no_query_feedback`:

```sh
test_dir=$PWD/compositor/tests
work=$(mktemp -d)
for stage in vert frag; do
    glslangValidator -V --vn "radv_occlusion_$stage" \
        -o "$work/radv-occlusion-$stage.h" "$test_dir/radv-occlusion.$stage"
done
cc -std=c11 -O2 -pthread -I"$work" "$test_dir/radv-occlusion.c" -lvulkan -o "$work/radv-occlusion"
"$work/radv-occlusion"
VN_PERF=no_query_feedback "$work/radv-occlusion"
```

For the event/reset window, run `"$work/radv-occlusion" --reset-race` with
and without `VN_PERF=no_query_feedback`. It first publishes a visible
query, resets the pool, signals an event, then holds the batch before any
appended query feedback. With `gate=held`, both `first` and `after-tail`
should read `VK_NOT_READY` (`1`), leave the sample sentinel unchanged and
report availability zero. A stale `VK_SUCCESS` with availability set
only in `first` indicates a query feedback ordering bug. `gate=timed-out`
(exit 77) is inconclusive: the test releases the tail after 500 ms to
allow drivers that drain the queue to return. This mode is intended for
the guest or an isolated test session, not an active desktop.

The host-only fix in `gpu-server/core/patches/0070-venus-query-feedback-reset-before-events.patch`
recognizes the guest's 64-bit query feedback copies and clears their
availability slots in the application's own `vkCmdResetQueryPool` command
buffer, before a following event can signal. It preserves the later Venus
feedback copy and all occlusion result values. The kvmhost gpud/lavapipe
before/after oracle needs the host-pointer-capable test renderer; the
production gpud does not include host-pointer import, and that
renderer cannot complete the fixture's initial software-Vulkan fence on
kvmhost. This does not test PS5 GPU ordering. In the working software stand-in,
unpatched `first` reads the previous generation while patched `first` returns
`VK_NOT_READY` with availability zero. The PS5 acceptance check is a
no-override Psychonauts 2 replay of the same scene.

Mesa 26.0.8 gates the feedback recording on `VN_PERF(NO_QUERY_FEEDBACK)`,
not on a dedicated host feature; changing advertised device capabilities
would disable unrelated functionality rather than safely select this path.

Run on the console or its guest only after the active game/session allows it.
Passing against a host software implementation validates the oracle, not PS5
query ordering. Close the Psychonauts 2 check by repeating the same scene
with no `VN_PERF` override and verifying that objects remain stable.

## ICD unload regression

The Venus-host lavapipe stand-in also applies
`venus-patches/0003-cpu-topology-unload.patch`. Mesa's CPU topology discovery
allocates L3 affinity masks once and publishes a shallow copy of the owning
pointer. The ICD destructor releases that allocation once and clears both
aliases; otherwise unloading the driver loses it. No preload or leak
suppression is used.

Exercise real physical-device enumeration and four unload/reload cycles:

```
env/run clang -g -fsanitize=address -Ibuild/mesa/sources/mesa-26.2.0-venus/include \
  deps/mesa/tests/driver-unload.c -ldl -o build/host/mesa-driver-unload
env/run env LD_LIBRARY_PATH="$PWD/build/host/sysroot/lib" \
  ASAN_OPTIONS=detect_leaks=1 PS5WL_NO_EXTERNAL_FD=true \
  build/host/mesa-driver-unload "$PWD/build/host/venus/lib/libvulkan_lvp.so"
```

The test deliberately calls `dlclose`, so retaining the library until process
exit cannot conceal an ICD-owned leak.

Observed after this patch: all four cycles enumerated one physical device
and the ASan/LeakSanitizer process exited 0 with `detect_leaks=1`, without
preloading the ICD or suppressing leaks. Host and PS5 Venus drivers and the
PS5 client payloads were rebuilt successfully with the cleanup applied.

## Vtest disconnect regression

`venus-patches/0004-vtest-terminal-io.patch` makes zero-byte socket reads and
writes fatal transport failures instead of allowing a no-progress loop.
Interrupted syscalls resume; EOF and other errors do not trigger reconnects.
`env/run python3 deps/mesa/tests/vtest-eof.py` runs the real host Venus
readback client against a local socket peer, drains its initialization
requests, then closes the peer's write half. The test requires an EOF
diagnostic and client termination within five seconds, not a harness kill.
Set `LD_LIBRARY_PATH=$PWD/build/host/sysroot/lib` for pinned host libraries.
Observed with the EOF patch: the real client emitted
`lost connection to rendering server on 8 read 0 0` and exited with SIGABRT
within the five-second deadline; the regression exited 0. It enables
`MESA_LOG_LEVEL=debug` because Venus transport diagnostics use Mesa's debug
log level.

`venus-patches/0005-rtasm-unload.patch` similarly releases the runtime
assembler's global `u_mm` heap and its 10-MiB executable mapping at ICD unload.
The simple enumeration regression does not exercise that graphics shader
path; the GPU server's cube-under-LeakSanitizer test covers its teardown.

## FreeBSD Venus thread identity

`venus-patches/0006-freebsd-thread-id.patch` fixes `vn_gettid`: FreeBSD
`SYS_thr_self` takes a `long *` output argument and returns status, not the
thread ID. The previous no-argument call could return the same error/status
for different threads or write through an unspecified argument. Venus uses
the identity for WSI present-worker locking and ring-watchdog ownership.
The patch passes the output pointer and refuses a failed identity query.

After preparing the Venus source with the normal build above:

```sh
env/run python3 deps/mesa/tests/thread-id.py host
env/run python3 deps/mesa/tests/thread-id.py ps5
```

The test compiles the actual `vn_gettid` function body from the prepared source,
not a duplicate implementation. It checks three simultaneously live threads
for positive, distinct IDs and 10,000 stable queries per thread. The PS5 output
is `build/ps5/venus-thread-id/ps5wl-venus-thread-id.elf`, a plain no-GPU payload
with logs on 9595; building it does not launch it.

## Vtest allocation-error propagation

`venus-patches/0007-vtest-checked-memory-allocation.patch` makes the vtest
transport require allocation replies. Otherwise Venus's asynchronous
`vkAllocateMemory` returns a successful client handle even when the server
rejects the allocation, and using that nonexistent renderer object fatally
disconnects the context. The kernel-backed transport keeps its existing policy.

With the sanitized GPU server built:

```sh
env/run python3 gpu-server/build.py host --sanitize
env/run python3 deps/mesa/tests/vtest-quota.py
```

The real Venus client allocates 80 MiB, requires OOM for another 80 MiB under
the server's 128-MiB host quota, frees the first allocation, and requires a new
80-MiB allocation to succeed on the same context. The test retains server and
client logs under `build/gpud/logs/quota`; no fake renderer or Vulkan calls are
used. This checks error propagation, not that a full-HD lavapipe swapchain fits
PS5's quota: lavapipe's single memory type charges optimal images as host memory,
whereas RADV's nonimportable memory types are device-only.

## Asynchronous WSI synchronization tracing

`venus-patches/0008-sync-trace.patch` adds `VN_DEBUG=wsi` stage messages around
the asynchronous present worker, its fence submit/wait, sync-fd wait and queue
flush lock. On PS5 it also exports `ps5wl_venus_set_log_handler`; the diagnostic
payload installs its existing ps5log sink before `vkCreateInstance`, so traces
remain visible while the WSI thread is blocked instead of sitting only in the
payload's captured stderr file. Normal payload builds do not bind the sink.
`0009-wsi-postwait-trace.patch` separates the post-fence chain reacquisition,
queue reacquisition and fence reset. `0010-wsi-cpu-stages.patch` installs an
optional WSI stage sink for `VN_DEBUG=wsi`: common CPU-image fence wait,
Wayland presentation-queue dispatch, shm memcpy, colorspace update, legacy
FIFO dispatch and platform-present completion. Other ICDs leave the sink
unset; Venus forwards it through the same host/PS5 logging path.
`0011-wsi-dispatch-stages.patch` further separates present-ID lock/condition
waits from the zero-timeout Wayland loader dispatch and subsequent relock.
`0012-wsi-initialization-trace.patch` reports display initialization stages,
globals and failure result/error values through that same optional sink.

```sh
env/run deps/mesa/build.sh host --driver venus
env/run deps/mesa/build.sh ps5 --driver venus
env/run clients/vkcube/build.sh host --driver venus --sync-trace
env/run clients/vkcube/build.sh ps5 --driver venus --sync-trace
```

`--sync-trace` is Venus-only and sets `VN_DEBUG=wsi` before driver loading.
The diagnostic payload requires its matching callback-enabled ICD rather than
silently dropping live logs. Existing driver paths, separate payloads, and
9590/9591 log ports are unchanged. The host driver still uses Mesa's normal
stderr logging; set `MESA_LOG_LEVEL=debug` when collecting those trace messages.

## PS5 scanout image export (Zink)

`0014-ps5-zink-scanout-image.patch` (built only with `-DPS5WL_PS5_SCANOUT=1`,
PS5 RADV/Zink) makes the guest's scanout resource aliasable by the compositor's
separate Vulkan device without a copy. gpud sets the hint while creating an
explicitly scanout-bound resource or a compatible 2D shared render target
(`ps5wl_scanout_wanted`, an executable export resolved with `dlsym`); Zink
then creates that RGBA8/BGRA8 optimal
2D image on its own memory (the guest storage the server hands over, 0198, or
the server's arena) with `VK_IMAGE_CREATE_ALIAS_BIT`, sampled usage and RADV's WSI
scanout hint, and forces Zink's `general_layout` so the image only ever holds
UNDEFINED/GENERAL. `interop_export_object` (reached through Mesa GL interop
`MesaGLInteropEGLExportObject` on the live GL texture) answers the exact image
description and a Mesa-owned lifetime ticket; `ps5wl_mesa_scanout_release` drops
it. Anything else is an ordinary Zink image and refuses the export. gpud's
header `gpu-server/include/ps5wl_venus_direct.h` is taken with `-iquote` from
the source tree, never from the sysroot copy.

## Memory: one heap, the GPU server's arena, guest storage (patches 0041, 0042, 0140, 0194, 0195, 0198, 0199, 0200, 0201, 0204)

The console has one memory, and Linux owns all of it but the host's fixed part; there is no "VRAM" split. What Mesa does with that:

- **One heap (0041).** RADV reports one DEVICE_LOCAL heap, the size of the direct-memory pool (`sceKernelGetDirectMemorySize`), and every memory type is
  DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT (two HOST_CACHED, two of each in the 32-bit window). No setting caps or splits it. The budget's usage is the
  application memory of the physical device's devices, host-pointer imports included (every Venus allocation of the server), its budget the whole heap.
  A guest reads the server's own budget (gpud 0230), which adds what the driver holds for its devices (`ps5wl_radv_context_bytes`, 0220).
- **A buffer direct memory has no room for lies in guest pages (0219).** The compositor's device and the queue's oversized command streams allocate from
  direct memory; with neither one block nor scattered pieces to be had they take a block of the process heap's guest pages (`ps5wl_guest_block_alloc`),
  mapped again at the buffer's own address. Contiguous scanout images are not served.
  A Venus client sees the heap its server reports (the game limit), not this one. A host pointer can be imported as any type the application can name
  but the 32-bit ones. That is what broke pf74's one heap: RADV's `radv_enable_unified_heap_on_apu` layout has no GTT type, upstream offers host pointers
  only the first cached GTT type, so every host-pointer import (how the compositor shows a guest screen window, wlroots 0005/0010) had no memory type.
- **The GPU server's devices allocate from its arena (0194).** A winsys asks `ps5wl_arena_device()` (gpu-server/include/ps5wl_gpu_guest.h, weak) when its
  device is created, on the creating thread. 1: every buffer of that device is `ps5wl_arena_alloc`'d guest RAM, 64 KiB pieces of the chunks the guest
  gave the server, never the direct pool; a 32-bit window or capture/replay buffer is an alias of the same pages at the address it needs (the window's
  arena range, the top of the device-memory region), found behind the arena's address with `sceKernelVirtualQuery`. Freeing removes the alias and every
  sparse alias, then gives the range back. Before mapping an alias RADV asks `ps5wl_gpu_map_room(bytes)` (weak) whether the console's page tables have
  room for it. When no run fits, the server asks the guest for more and waits for it (at most 2 s) only on a client's own thread; a failed allocation is
  `VK_ERROR_OUT_OF_DEVICE_MEMORY`. Otherwise (the compositor's device, a process without the server) buffers are direct memory as before: one extent,
  else scattered pieces (0042). The queue's ring, marker and oversized command streams are the process's and stay direct memory.
- **Imported memory is retired after the GPU (0199).** Destroying a host-pointer buffer takes the deferred-free path of 0060: once the queue's marker
  passed the last submission made before the destroy, its sparse aliases go and the server's `ps5wl_host_pointer_retired(pointer, bytes)` is called
  (weak; `ps5wl_host_pointer_imported` came inside the `vkAllocateMemory` that made it). A lost queue never retires, so the server never frees those pages.
  `ps5wl_radv_reap_retired()` (exported) retires what is done without waiting, for the server's proofs.
- **Command streams (0200)** start with 8 KiB; a split opens a chunk the size of the one it closes; a reset stream starts small again; finished chunks go
  to one spare list per device, at most 16 MiB (before: 80 KiB per command buffer, doubling per split, every chunk kept per command buffer).
- **A game's big command-stream chunks are guest RAM (0204).** On a Venus context's device of the server, a chunk of 64 KiB or more comes from the
  arena (`ps5wl_arena_alloc`), as a native driver keeps its IBs in GTT: the game's command buffers are charged to the game, not to the server's heap. The
  recording runs on the context's thread, where the arena waits for the guest's next chunk; a failure is the stream's out-of-memory. The server's Zink
  (shared threads) and the other devices keep the heap; each chunk goes back where it came from.
- **Zink's cache of freed buffers (0201)** holds at most 64 MiB (an eighth of the one heap was 1.46 GiB of the server's arena).
- **Contexts let go of deleted textures (0206).** The server deletes a guest's texture on a context of its own; every other context keeps it bound to its
  texture unit until something else is bound there, and an idle one keeps what its last draw and its finished batches used. The state tracker hands the
  server a function that makes the current context drop all three (`ps5wl_gl_trim_register`, weak). 0211 adds the two references a context keeps
  of what it drew with last when it draws nothing more: the texture unit's own, and the one on its empty current batch.
- **Idle contexts keep no deleted buffer (0214).** Contexts share their objects, but a deleted buffer stayed in every other context's vertex arrays and
  uniform, storage and image slots, in the driver's own slots, and on the list of buffers their creating context frees when it makes its next one. The
  same trim call as above drops all of them. The server's renderer had kept its own references, too (gpud patch 0229).
- **Zink submits batches in the order of their numbers (0207).** A batch's number is its value of one timeline semaphore for all contexts, and a reached number
  counts for every batch before it. Zink took the number before the queue's lock; with `GALLIUM_THREAD=0` every context submits on its own thread, so a later
  number could go first, and what the earlier batch still used was freed. Upstream still does this.
- **Zink contexts reference what they point at (0208, 0209, 0210).** The server uses and deletes one GL object on several contexts and threads. A context now
  references the resources on its list of needed barriers (every flush of any context takes off what is bound nowhere: an idle context keeps no deleted
  texture), its bound shaders and the program of its last draw, and a batch's list of waiting fences has a lock (upstream d849eadd1579).
- **Zink contexts end alone (0212, 0213).** An ending context waited for the whole GPU queue with the queue's lock held, so no other program could submit
  meanwhile; it waits for its own last batch now. Its GL programs go with it, not with the last of their shaders, which programs of other contexts can share.
- **What waits for a killed program ends (0221).** Submissions can wait for a timeline semaphore that only their program would have signalled. When it is
  gone, the server asks for `vkDeviceEndWaitsPS5WL` (`vkGetDeviceProcAddr`): what can run does, in order; once every queue's first submission waits, the
  command buffers of the queued ones are dropped and their semaphores and fences signalled.
- **Work that waits for `vkSetEvent` leaves the GPU to the others (0222).** The console's one GPU queue runs every program's work in order, so a wait for an
  event that only its program can set would stop them all. RADV knows what each event will be when a submission gets to its wait (`radv_event.c`); one that
  needs a `vkSetEvent` still to come stays in its `vk_queue` until that is called, and is dropped at once when the program is gone. Only a command buffer that
  shows its program something before it waits (it sets or resets an event, ends a query) goes to the GPU all the same, as the program may look for that first;
  when the program is gone, the driver sets the event for it. Events the GPU sets itself are left to it. Test: `tests/radv-event-wait.sh`, the real RADV with
  the PS5 winsys over a GPU model that runs packets in order.
- **A pipeline library keeps its embedded samplers (0224, 0225).** Upstream 0b82dbf0. With descriptor heaps a shader's samplers can come with the pipeline, by pointer. A
  library out of the shader cache keeps its stages to compile them when it is linked, and kept those pointers: by then the memory held something else, and the compositor
  ended at a border colour that was none (Borderlands 4's shader preparation in Steam, v0.1.373 to v0.1.375). Shaders linked from such memory may be in the disk cache; 0225
  gives shaders with embedded samplers another key, and only those. Test: `tests/radv-library-samplers.sh`, libraries linked after the program's memory is gone.
- **Guest RAM as host pointers.** Venus allocations and Zink's guest storage are the server's mappings of guest runs, imported with
  `VkImportMemoryHostPointerInfoEXT`: 16 KiB-aligned address and size, granted GPU access over the whole range, never unmapped or re-protected by RADV.
  A buffer's GPU address is its CPU address, so binding an image where `address + offset` is not aligned for it fails (`radv_BindImageMemory2`).
  Memory for descriptor heaps is the exception (0223): shaders reach a heap through a 32-bit pointer, so while the server says so (`ps5wl_radv_import_window32`)
  the pages are mapped again in the 32-bit window, and that is the GPU address. Test: `tests/radv-heap-window.sh`.
  `ps5wl_radv_memory_direct` reports such memory when it is one physical extent (a screen buffer the guest gave one piece), so its image can be scanned out.
  A screen buffer in several pieces is exported by the address of the server's mapping instead, and the compositor composites it (0205).
- **Sparse binds (0140)** map the direct memory behind a buffer that has none of its own, one map per physically continuous run, and the aperture records
  which buffer each bound range maps: freeing a buffer (the deferred reap, imported buffers' too) puts every range still bound to it back to
  the null PRT PTE, as amdgpu drops a freed BO's mappings.
- **Screen buffers (0195)** are 2 MiB aligned and sized only on a device that can give one piece of direct memory (the compositor's); the server's arena
  never rounds a small image up.
- **Zink guest storage (0198).** The guest kernel asks the server per shape how much a desktop GL resource needs and then creates it on its own pages. The
  server answers through Zink on the creating thread: `ps5wl_storage_probe(bytes, alignment)` (a probe: Zink reports what a host-memory import of the
  resource needs, in whole import pages, and allocates nothing) and `ps5wl_storage_take(&va, &bytes)` (the resource's memory is that guest RAM: imported as
  an allocation of its own, never suballocated or cached; too small or misaligned storage fails the resource). Imports, sparse, dma-buf and video
  resources never take storage. A texture that may take storage is created as a storage image (where its format allows) and with its sRGB twin format
  from the start, so Zink never replaces its backing object later (which would hold the texture twice, the guest's pages unused). Compiled on Linux too;
  the FreeBSD test bed's Zink uses the same patch.
- **Venus LINEAR images shared with GL** are no longer special: the shared-memory backing and mapping reuse (old 0046-0048) and Zink's opaque-fd offset
  import of them (old 0050-0052) are gone; the server aliases Venus images over guest pages. For that Zink makes a linear texture over them when `GL_TEXTURE_TILING_EXT` asks for one, keeps
  the bytes and answers the server's question about the image's layout (0215); without it every Vulkan window is refused and black. Exportable opaque-fd memory (0027) remains for Venus clients
  without guest pages.

Host tests: `tests/radv-direct-memory.c` (free extents, scattered pieces, guest RAM walked by the memory behind its address, merged runs, holes),
`tests/radv-prt-isolation.c` (the real `radv_ps5_prt.c` over mocked SDK calls: binds of guest RAM, a failed bind losing one device, aliases forgotten
exactly after rebinds and unbinds cut them), `tests/zink-guest-storage.c` (Zink on lavapipe through surfaceless EGL/GLES: a probe reports and allocates
nothing, a taken storage receives the texture's pixels, storage too small fails the texture, a first use as a storage image still writes the storage,
deleted buffers give their memory back), `tests/radv-import-retire.py` (host model: retired only after the marker, once, never on a lost queue; imports in
the budget; a host-memory image import finds a type; mutants), `tests/radv-cs-chunks.py` (the real chunk code: sizes, splits, reset, cap, arena chunks on Venus devices; mutants).
Untested on the console.

## The geometry-shader-as-compute heap is sized from record-time bounds (patch 0122)

Every command buffer that ran a GS-as-compute draw kept a 64 MiB heap BO (`radv_gs_compute_heap`, recipe patch 0004) until it was destroyed: 256 MiB across four devices in the
2026-12-18 Borderlands 4 run, 7% of the 3.5 GiB host pool (the `65536K:1/64M` buckets of the `host-memory: radv devices` line). The heap is a GPU bump allocator and a draw that does
not fit draws nothing, so a heap is smaller than 64 MiB only for draws whose demand is known when they are recorded: the primitive restart draw of CPU-known counts, whose unrolled
index buffer and setup allocations (vertex outputs, count buffer, output indices) are bounded by the counts alone (`radv_ps5_gs_heap_restart_need`, aligned as `poly_heap_alloc_offs`
does). Indirect, byte-count and tessellated draws (counts written by the GPU) keep the 64 MiB heap, shared as before; a bound the 64 MiB heap cannot hold goes there too. Bounded draws
are promised their bytes of the command buffer's bounded heap; one that does not fit what is left gets a new heap (at least twice the old one and at least the draw), the old one kept
until reset because earlier draws read it. The first heap of a recording is the device's peak of such recordings at least; reset frees outgrown heaps and keeps a single one unless it
is over twice the peak. Restart draws no longer share the 64 MiB heap, so draws that did have more room, never less. Console only, untested on the console; the command buffer and device
files were not compiled here. Host test: `deps/mesa/tests/radv-gs-heap.c` models the shaders' allocations (read from `cl/radv_gs_compute.cl`, not run) over 3000 random recordings: no bounded draw
is dropped and nothing the 64 MiB heap draws is; fifteen mutants of the header fail it.

## A pipeline create of 250 ms or more says where the time went (patch 0123)

The SotTR pf160 load had one native `vkCreateGraphicsPipelines` (ctx 20, compile ring `7f98b825c760`) take 4001 ms. Its `RADV_CACHE` record ended 0.2 ms into the call as a miss, no
`RADV_COMPILE` record followed (the pf window had closed 21 ms in, so a compile record would have been dropped), the GPU ran normal short jobs, the host had free direct memory, and
the thread's CPU clock did not move in the next window: it was blocked, not computing. The code leaves three places that block after a miss with no CPU use: the in-flight wait of
patch 0068 (another thread compiling the same key), the shader arena and upload waits in `radv_shader_create`, and the shader cache DB locks. The profile cannot tell them apart.
Every graphics and compute create now times its in-flight wait (naming the thread it waited for and how long that one had been compiling), its compile and its shader creation, and
reads the thread's CPU clock; one that took 250 ms or more prints `radv/ps5 slow pipeline: type= hash= wall_ms= cpu_ms= wait_ms= owner= owner_age_ms= compile_ms= create_ms= result=`
on stderr. `wait_ms` near `wall_ms` is the dedupe wait; `cpu_ms` far below `wall_ms` with small `wait_ms`, `compile_ms` and `create_ms` is a block elsewhere in the create (the cache
insert, an allocator or a lock). Nothing else changes. Host test: `deps/mesa/tests/radv-inflight.py` (wait accounting and the line).

## The shader cache: what persists, what a new build costs, and eviction in real time (patch 0124)

The native cache is `PS5WL_DATA_ROOT/cache` (`/data/inneros/native/cache` on the console): Mesa's database type, one part, two databases (`RADV` and the 32 MiB `radv_builtin_shaders`). It is on
`/data` and survived 83 launches and reboots in the pf95b run; a launch of the same build hits it (the SotTR pf160 session: 1782 of 1930 sampled creates hit, a lookup is 0.01 ms at the median
and 0.5 ms at p99; the 148 misses compile at about 100 ms each). It is not too small: the 2026-12-18 copy holds 271,630 entries in 457 MB.

What costs a load is the key. RADV's cache id (`-Dradv-build-id`) was a sha256 of the Mesa tarball, every patch and the winsys sources, and every entry carries it, so a new build found nothing of
the old ones. The copy holds ten ids, in file order: six SotTR-only builds of 14.3k to 15.3k entries each (the same game's set, compiled again each time), then 50.5k, 22.1k, 31.1k and 78.8k entries;
193k entries (71%, 316 MB) belong to builds that no longer run. The first launch of a game after a new build compiled all of it again, with the compile rings on a saturated CPU.

### The id covers what can change a shader binary (`deps/mesa/cache_id.py`)

The key of every entry already holds the run-time compiler inputs: `device->cache_hash` hashes `ac_compiler_info`, the compiler's `hw` values and its `key` bits (`radv_device_init_cache_key`), and
the winsys fills them (the `radeon_info` subset, `hw.address_prt_wa_control_bit`, ...). So the id has to cover the code that turns (SPIR-V, state, those inputs) into a binary, and the build flags:
`-Dradv-build-id` is now a hash of the flags that reach the compiler (C and C++ flags, the drivers, the RADV options, the compiler's version, on the console the cross toolchain files), of every
non-C file under `include`, `src/amd`, `src/c11`, `src/compiler`, `src/gallium/include`, `src/poly`, `src/util` and `src/vulkan` (generator scripts, XML registries, `.cl` shaders, build files), and of
every C and C++ source there plus every file the textual `#include` closure reaches (a superset of what a compiler reads), except the C files of the PS5 winsys, `radv_queue.c`,
`radv_cmd_buffer.c` and the disk cache's storage code (`disk_cache.c`, `mesa_cache_db.c`, ...): submission, waiting, memory and bytes in and out, through which no shader binary passes. A winsys
header a compile file includes counts (the closure), so does the physical device (it fills the compiler inputs). A change that only touches the denied files keeps the cache; any change to ACO, NIR,
the RADV compile files, a header they read, a generator, the flags, or a new source file, changes it. The environment debug switches (`ACO_DEBUG`, `RADV_PS5_GS_COMPUTE`, ...) are not part of it, as
upstream.

Replaying the 60 commits that touched the patches since 12-13 gives 32 distinct ids, where the patch-byte id gave one per commit that changed a patch (56 for the first 58).

Proof, on kvmhost, in the host-model RADV (the PS5 winsys on Linux, built in the frontend's build container): `deps/mesa/tests/radv-cache-id-corpus.py` makes 139 pipelines (graphics with geometry
and tessellation, and compute) from 310 GLSL shaders (the SaschaWillems/Vulkan shaders compiled to SPIR-V; the SotTR and BL4 shaders are not in the copied cache, which holds the compiled binaries
and not their SPIR-V) and compares the pipeline cache data of two builds object by object, by key. The corpus is deterministic (two runs of one build: 343 objects, all identical).

| pair | ids | result |
| --- | --- | --- |
| 0095 vs 0099 (patches 0096 to 0099: tess-ring recheck, TF preamble and AGC once, GPU-written upload slots, stall dump) | equal | all 343 objects (134 pipeline objects, 209 shader binaries) have the same keys and the same bytes |
| 0112 vs 0113 reworked (the flexible spill limits, the disk cache write-backlog cap, the software queue with its feeder thread) | equal | all 343 objects have the same keys and the same bytes |
| 0106 vs 0109 (0107 `spi_cu_en` all ones, the EGL context-create relaxation) | equal | all 343 objects have the same keys and the same bytes |
| 0105 vs 0106 (the SMEM null-PRT control bit, a winsys value that is a compiler input) | equal | the 209 shader binaries are byte-identical (none uses the mitigation); the 134 pipeline objects have other keys, because the input is in `cache_hash`, so the old ones are never read |
| before 0102 vs 0102 (ACO shader hazards, which also add compiler inputs) | different | the 35 shader binaries it leaves alone are byte-identical; 174 binaries and all 134 pipelines have other keys |
| 0102 vs 0102 with the ACO scheduler's move limits changed | different | 134 of the 209 shader binaries change (other keys); all 134 pipeline keys stay and 113 of those pipelines now point at other binaries: under one id, the old entries would have been wrong |

`deps/mesa/tests/radv-cache-id.py` tests the rules on a small tree (the denied files keep the id, 17 kinds of change to compile inputs change it, a header in a disabled `#if` or with a name that
exists twice counts, an `#include` of a macro is refused) and, with `--src` and `--build`, checks against the build graph: the 656 compile units of the host-model build (`ninja -t deps`) and the
1656 inputs of `libvulkan_radeon.so` (`ninja -t inputs`) read no file of the hashed roots that is not hashed, and none outside them (except the Wayland loader and two generators of the git hash
and Windows module definitions): it found `src/poly` (the geometry-shader-as-compute lowering), the packet headers that a script reads, and the headers of `.cl` shaders, which are now covered.
The first build with this id has a new id, so it starts empty once.

### The same for OpenGL (`gl_cache_id`, patch 0216)

Zink's disk cache, and with it every GL program binary (vrend stores one per guest program), was named after libgallium's build id. Any patch to Zink or the state tracker
emptied both, and the first picture of the desktop waited 1.7 to 3.4 s for one of KWin's programs (pf292, pf295: `binary rejected=54` and `rejected=12` after two such builds).
`-Dzink-build-id` is a hash of what a linked program holds: the GLSL compiler, NIR, the GL front end, and of Zink only the functions that set NIR options and caps or run in
`zink_shader_finalize`, with all they reach. RADV's id is hashed in at run time. `GL_RELEASED` maps the sources that were released under a libgallium build id to that id.

`deps/mesa/tests/gl-cache-id.py` tests the rules, with `--src` on the real files. `deps/mesa/tests/gl-cache-builds.sh` builds Mesa three times: a release with other code outside the compiler
takes the first one's program binary and compiles the same; one with another NIR option refuses it. When the id does change, vrend links the stored programs again while Linux boots (gpud 0228).

`env/shader-cache-ids.json` holds both ids of the last release; `.github/shader_cache_ids.py` stops a build that changes one unintentionally.

When the data file is full, the database evicts the half used longest ago, under the lock every cache read and write of the process takes, while it rewrites the file. Two things made that
wrong here. The access times were `os_time_get_nano()`, CLOCK_MONOTONIC from boot: an entry used in a boot that had run for a day carried a larger time than one used a minute ago in the next
boot (the copy's per-build maxima are 66591 s, 18757 s, 5682 s, in no order of age), so the eviction would have taken the current build's entries first and kept the dead ones; they are wall-clock
now, entries written before this are older than any wall-clock time and go first. And the cap was 8 GiB, a pause of rewriting up to 4 GiB: it is 1 GiB, Mesa's own default (the half rewritten is
at most 512 MiB; one build is about 150 MB). Host test: `deps/mesa/tests/cache-db-time.sh` runs the real `mesa_cache_db.c` through two boots with faked clocks (the current build's entries all
survive; the monotonic clock loses them).

### A hit does its file read outside the lock (patch 0129, needs 0124)

BL4's ring PC samples put 3428 samples in `mesa_db_lock` and 3079 more in a `read`/`write` system call made under it, and 1211 pipeline creations of 250 ms or more used no CPU: the one `flock_mtx`
of the owned database was held across the file read of a hit, the write-back of its access time to the index file, and every other thread's write and compaction, so the compile rings queued behind
each other (a convoy: one slow read, all the others wait).  A hit now takes the lock for the hash lookup alone (offset, size, the database's `generation`), reads the entry with `pread` on the data
file's descriptor without it and checks key and CRC; a compaction or a zap bumps the generation, so a read that raced one is a miss, not a zap.  A hit's access time is queued on a list of the dirty
entries (no walk of the table) and written to the index file in batches of 256 by `pwrite` outside the lock; a compaction, a zap and the close wait for a batch in flight.  The write path and the
databases of several processes are unchanged.  The hash entries are zero-initialised now: `time_dirty` was never set where an entry is made, so an entry could start "dirty" and its access time was
never queued (UBSAN: `load of value 190, which is not a valid value for type '_Bool'`).  A hit still reads its blob from the file (page cache) rather than from memory: the data is about 150 MB per build and
a shader is read once per process.  Host test: `deps/mesa/tests/cache-db-reads.sh` (the real `mesa_cache_db.c` with a 300 ms `pread` injected: a lookup meanwhile takes 0.0 to 0.1 ms, and fails on the tree
without 0129 at 300 ms; six readers racing a writer with compactions; the index file's access times; run clean under `SAN=address,undefined` and, with `setarch x86_64 -R`, `SAN=thread`; a `ralloc`
in place of the `rzalloc` fails it under `MALLOC_PERTURB_`).

### The index in memory is one flat array (patch 0202)

Each cache entry was a ralloc'd 32-byte struct (80 bytes with the ralloc header) in a pointer hash table, about 128 bytes of heap per entry: the GPU server's 2 GiB RADV cache held
546,419 entries, 68 MiB of the server's heap for the index. The entries are now inline in one open-addressed array keyed by their hash (linear probing, at most seven eighths full,
removal by moving the following entries back): 32 bytes a slot, 42 bytes an entry measured at 200,000. The cache size stays 2 GiB. Entries move when the array grows or one goes, so
the list of unwritten access times keeps hashes and a compaction finds its entries again by hash at the swap. Host test: `deps/mesa/tests/cache-db-index.sh` (heap per entry, owned
and loaded shared; reads, removals, a duplicate write; the table before it measures 130.7 bytes an entry and fails); `cache-db-reads.sh` and `cache-db-time.sh` pass on it.

### One pool of writer threads for every disk cache (patch 0203)

Every `disk_cache` started its own queue of four "disk$" writer threads; the GPU server has a RADV physical device per Venus context and Zink screen, with two caches each (the
shader cache and the built-in shaders'): 36 of those threads, each with a stack slot of the server's. The queue is now the process's (four threads, started by the first cache, growing
instead of making a producer wait); a cache's jobs are still the drainers of its own backlog, and `disk_cache_wait_for_idle` / `disk_cache_destroy` wait for that cache's drainers
only. Host test: `deps/mesa/tests/disk-cache-writers.c` (eight caches run four writer threads in all, 32 before; entries read back; caches destroyed with full backlogs).

## The stages of a graphics pipeline compile on idle helper threads (patch 0130)

The compile rings compile one pipeline at a time per ring thread, stage after stage (SPIR-V to NIR, the NIR optimise / lowering loops, ACO).  RADV has no thread pool and no deferred operations in this tree (the
premise that upstream RADV compiles a pipeline's stages in parallel is wrong: it does not), so `radv_ps5_stage_pool.{c,h}` adds one: `radv_ps5_par_for(n, fn, ctx)` runs the independent per-stage units
of five loops of `radv_graphics_shaders_compile` / `radv_graphics_shaders_nir_to_asm` on the caller and up to `PS5WL_RADV_STAGE_WORKERS` helper threads (default 3, 0 = off).  The caller claims units
from one counter, fragment stage first, and never waits for a helper that has not started one; a job is offered only while fewer than `PS5WL_RADV_COMPILE_CAP` (default 4) threads compile, so a
compile phase with many rings gets no helpers and the in-game case (1-3 compiles at a time on an idle machine, 0.4-0.7 s each) does.  The helpers keep the callers' scheduling priority (a lower one
invites an inversion: the caller would wait for a claimed unit behind busy FIFO threads).  The slow-pipeline line gains `stage_ms=` and `par=` fields.

What it is worth, measured with the real RADV/ACO on a Linux host over Mesa's AMDGPU noop DRM shim (`deps/mesa/tests/radv-stage-pool/run.sh`, which also lists how to build that): one create at a time the saving is
the shorter stage, at best (balanced stages 105 to 63-69 ms; pixel-heavy 78 to 60 ms; vertex-heavy 272 to 231-250 ms); 2 concurrent compiles +45% throughput, 3 compiles with 4 spinning threads +2-6% (a higher cap buys 8-10% there and a 3 ms wake delay for other threads), 4 or more
compiles unchanged.  The console's stage split (the number that decides it) is unknown until a run prints `stage_ms=`.  What the original ask also looked at: the compile rings run FIFO 700 like the main ring
and the compositor (`gpud venus sched` lines), the machine is not CPU-bound in either phase (the load phase uses 3.6 of the game's 13 CPUs), so a priority change between the rings has no evidence behind it.
It changes RADV's shader cache id.  Host tests: `tests/radv-stage-pool-model.c` (the real file, ASan/UBSan and TSan, 13 mutants) and the ISA equality check in `run.sh`.

## A lost GPU queue is recovered, a failed bind loses only its device (patches 0140, 0141, 0142)

pf183: a game context's sparse bind failed, the compositor's next submit answered `VK_ERROR_DEVICE_LOST`, the compositor ended and every Linux process with it. pf184: the same
loss left the queue lost for good (`fe: gpuq lost=1`, `sub=done` frozen for 830 s) and a Quit could not complete: the guest's HALT waits for gpud's GPU-retire proof, which a lost queue never gave.

- **0140** `ps5_prt_map` maps a buffer of guest RAM by the direct memory behind its address, and a freed buffer's aliases leave the aperture (see "Memory" above).
- **0141** a failed sparse bind or unbind loses its own device (`radv_ps5_device_lost_{mark,test,forget}`, keyed by winsys, in `radv_ps5_prt.c`; kept out of `struct radv_ps5_winsys`, whose header is hashed into
  the RADV cache id) and no longer clears the shared PRT aperture or marks the process's one queue lost; host test `tests/radv-prt-isolation.c` (the real `radv_ps5_prt.c` over mocked SDK calls).
- **0142** queue recovery (`radv_ps5_queue_recover.h` has the design). A lost queue (a stall of `RADV_PS5_STALL_NS`, AGC refusing a submission, no memory for a job) used to be lost for the life of the process. Now, and only
  after a loss: the feeder has dropped what was published (bounded wait), the queue gets a **new ring and a new completion marker** (the old ones are kept until the next recovery, which takes them, 0218: a GPU that was only wedged may still run
  the old words and write the old marker), the sequence numbers go on (completed := submitted), the deferred frees of the lost queue stay resident, the tessellation/off-chip state AGC holds is forgotten, every **device with a
  published, unfinished submission is lost** (the stall records name it; the others had nothing in flight and go on), and a **probe** (the GPU clock packet, submitted through AGC and waited for) must land before the queue is let
  go: the GPU runs in order, so a probe that lands also proves nothing of the old queue still runs. A probe that does not land leaves the queue lost and is retried (the ring was already swapped: no second swap). The generation
  (`ps5wl_radv_queue_generation`) counts recoveries; at most 3 per process (together they keep one more 16 MiB ring and marker page). `ps5wl_radv_gpu_retire_state()` (-1 after a loss) goes back to normal when a recovery succeeded.
  Triggers: the winsys arms a background recovery when it marks the queue lost (after 1 s, 5 s, 15 s), and the compositor calls `ps5wl_radv_queue_recover()` when its renderer is lost (it also reads `ps5wl_radv_queue_lost()`).
  gpud drops its own lost latch when the generation changes (`gpud_gpu_retire_state`), so guest windows can be released and the HALT can complete again.
  **Kill switch: `PS5WL_RADV_QUEUE_RECOVERY=0`** (read at every attempt, by the arm and by the exports) makes a lost queue lost for good again, exactly as before. The normal queue creation (`radv_ps5_queue_create`,
  `radv_ps5_winsys_create`, `radv_ps5_queue_get`) and the cache-id headers are byte-identical to before the patch (the test hashes them).
  What Sony's GPU reset leaves usable for a process is not known; the patch assumes only that a new submission through the calls that worked before the loss is accepted again, and the probe checks it at every recovery.
  Not done: amdgpu also resubmits an innocent context's dropped jobs; here a device with unfinished work is lost, whoever it is (the compositor then makes a new device: `compositor/README.md`, "Renderer loss").
  Host test `tests/radv-queue-recover.py` (`radv-queue-recover.c`): the real ring, feeder, recovery, per-device registry and guilty selection cut out of the sources, over a fake GPU/AGC; four devices submit from their own
  threads, the GPU wedges, the stall check marks the queue lost mid-submit, the recovery swaps ring and marker (probe fails, then lands after the GPU takes work again: old submissions finish late from the old ring into the old
  marker, intact), devices 0 and 1 (unfinished work) are lost and 2 and 3 (nothing in flight) submit on; kill switch, stuck feeder, the bound of 3 recoveries; 4 mutants killed (no guilty marking, old marker kept, old ring freed,
  queue never unlost). Untested on the console.

## A sync wait that lasts lets go of gpud's renderer lock (patch 0144)

Zink waits for its batches (vkWaitSemaphores, vkWaitForFences) in `radv_ps5_sync_wait_many`, on the thread that holds gpud's renderer lock (`virgl_lock`), inside a vrend GL call.  In
the Spotify session of 2026-12-19 (collector pf95b, pf199, log 2650-2666 s) one such wait lasted past 13.7 s while the GPU was idle and nothing was submitted; every other client of the
renderer, KWin among them, waited behind the lock and the guest's desktop stopped (`gpud stall-sample virgl_lock held_ms=13762 waiting=2`).  Now a wait that has lasted 20 ms
(`RADV_PS5_WAIT_PAUSE_NS`; the longest ordinary wait of a 15 s window is 8 ms) lets go of the lock through `ps5wl_gpud_renderer_wait_begin` / `_end` (gpud's vtest.c and vrend:
released where vrend allows it, kept and counted where not) with no RADV lock held at either end, and takes it back in the lock's FIFO before the wait returns; a GPU wait is in slices
until then.  A wait of 2 s says what it waits for on stderr (`radv/ps5: a wait on N sync(s) has lasted ...: a signal has not been submitted | every signal is submitted ...; gpud's
renderer lock is let go | kept`), and gpud logs `gpud renderer-wait: lock let go for a long wait` (1st, 2nd, 4th ... release).  `winsys/ps5` is denied by `cache_id.py`: the RADV cache id
does not change.  Not known: why the signal of the 13.7 s wait never came (the sampler shows the thread, not the signal); the pause removes what the lock made of it, not the wait.
Host test `tests/radv-sync-wait-lock.py` (`radv-sync-wait-lock.c`): the real `radv_ps5_sync_wait_many` cut out of the patched source, gpud's real fair lock and release logic: a signal that is
submitted under the renderer lock (A times out when the lock is kept, completes when it is let go), B and C complete 2124 sections during a 1.2 s wait, the lock is back with A, a short
wait never lets go, a refused release keeps the old behaviour, the hooks run with the sync lock not held; 6 mutants killed.  Untested on the console.

