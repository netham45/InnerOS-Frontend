# Venus/vtest research — draft, not a plan

**Historical research record.** The original investigation below stopped before
any Venus presentation or PS5 build. Its frozen experiments now live under
`venus-research/`; they are not the live server. The approved architecture is
`PLAN.md`, and the in-process G1 implementation is described at the end of this
document.

## Finding and feasibility boundary

**Unmodified virglrenderer 1.2.0 vtest is not a usable no-Vulkan-fd transport for
PS5 RADV.** Its host-visible device-memory blob path needs Vulkan external-memory
fd export/import. The separate command/reply/ring shared-memory path does not.
Ordinary POSIX shared-memory fds passed with SCM_RIGHTS are not Vulkan external
memory fds; preserving that distinction is central to this investigation.

**[INFERENCE] A server-owned SHM_ANON allocation imported with
VK_EXT_external_memory_host could replace the device-memory export path without
changing the existing vtest client blob-create message.** This is a plausible
adaptation, not a demonstrated feasibility result. Host execution, memory-type
compatibility, lifetime correctness, PS5 GPU access to SHM_ANON mappings, and
actual presentation remain unproven. Client-created SHM pages require additional
protocol work and are not interchangeable with the server-owned proposal.

The full originally requested acceptance (Venus vkcube frames to ps5wl with fd
extensions disabled, plus PS5 compilation) was **not reached** before the stop.
No implementation or additional builds should be inferred from these notes.

## Exact source pins and citation convention

`deps/versions.lock.json:14-18` contains the pins below. Ps5Deps added the two new
entries after receiving locally measured SHA256 values; existing pins were not
changed by this assignment.

| Component | Pin | Archive SHA256 |
| --- | --- | --- |
| Mesa | 26.2.0, tag `mesa-26.2.0` | `efd4bb08cdb7c365a812cd4e6c9202ab55b2f22cdcd13c7d6c4f9647b799a4ef` |
| pacbrew PS5 Mesa patch recipe | commit `722187f0ee246c0d7d57401c8a97de1c7f4e2ff0` | `26c85165813c98d372f8ce5f4aa9a5d3e0bbfd13a6c858c4e44494e7fdcdea8e` |
| virglrenderer | 1.2.0, tag `1.2.0` | `f4f52db11297b52b35c8c2d5bf5e21b7997b52f8bfad99ea2b1c155997cff4ad` |
| libepoxy | 1.5.10, tag `1.5.10` | `a7ced37f4102b745ac86d6a70a9da399cc139ff168ba6b8002b4d8d43c900c15` |
| Vulkan-Tools / cube | 1.4.341, commit `48a4bcbdf619e57204783f8c1a04c76c160ddd5b` | `a7d94a95e8c4b4331ab291638b16d1ce622cee9a1e65389790af3d3fbe2f98b7` |

Primary sources:

- [Mesa 26.2.0 archive](https://mesa.freedesktop.org/archive/mesa-26.2.0.tar.xz)
  and [tagged source](https://gitlab.freedesktop.org/mesa/mesa/-/tree/mesa-26.2.0).
- [pacbrew pinned source](https://github.com/ps5-payload-dev/pacbrew-repo/tree/722187f0ee246c0d7d57401c8a97de1c7f4e2ff0/mesa).
- [virglrenderer 1.2.0 archive](https://gitlab.freedesktop.org/virgl/virglrenderer/-/archive/1.2.0/virglrenderer-1.2.0.tar.bz2)
  and [tagged source](https://gitlab.freedesktop.org/virgl/virglrenderer/-/tree/1.2.0).
- [libepoxy 1.5.10 source](https://github.com/anholt/libepoxy/tree/1.5.10).

Below, `V:` means a file in the **unmodified virglrenderer 1.2.0 archive**;
line numbers do not include our experimental patches. Sources were extracted to
`build/host/sources/virglrenderer-1.2.0` and
`build/gpu-server/sources/virglrenderer-1.2.0`. The former has experimental source
edits and therefore shifted line numbers. Use the pinned archive for original
`V:` citations. `M:` means the prepared Mesa 26.2.0 tree at
`build/mesa/sources/mesa-26.2.0`, including the existing pacbrew/repository patches
at research time. The research did not edit that shared Mesa tree.

## What vtest actually shares

### Client transport and blob flags

- `M:src/virtio/vulkan/vn_renderer_vtest.c:318-353` sends
  `VCMD_RESOURCE_CREATE_BLOB` with type, flags, 64-bit size and 64-bit blob ID;
  it reads a resource ID and **receives an fd from the server**. There is no
  client-provided fd in this request.
- **S1 (dma-buf over SHM, `core/patches/0007-dmabuf-over-shm.patch`, `vtest/vtest.c`).** The upstream
  vtest has no import. gpud adds, outside the range virglrenderer uses:
  `GET_PARAM(0x100)` -> `[valid=1, value=1]` and `VCMD 0x100 RESOURCE_IMPORT [res_id, size_lo, size_hi, 0]`
  followed by ONE data byte in a separate message that carries ONE `SCM_RIGHTS` descriptor (the exporter's blob
  object); the reply is `[errno]` and a failure never disconnects. Resource ids are gpud-wide (one counter): the
  importer registers the object under the exporter's id, which is the id the exporter's Venus embeds in its command
  stream. vkr maps an imported SHM resource at the host-pointer alignment and imports it with
  `VkImportMemoryHostPointerInfoEXT`; an import is never exported again. Test: `tests/vtest-import.py`
  (`--standin` runs the same wire contract against virglrenderer's `virgl_test_server --no-fork --multi-clients` with
  the stand-in's `0008` patch). `ps5wl_gpud_wait_resource_idle(fd, timeout_ms)` is the compositor's side of the
  ordering (S2): it resolves the descriptor to the connections holding that object by `(st_dev, st_ino)` and waits
  for the fences they had submitted before the call.
- `V:vtest/vtest_protocol.h:179-191` defines `GUEST=1`, `HOST3D=2`,
  `HOST3D_GUEST=3`; `MAPPABLE=1<<0`, `SHAREABLE=1<<1`, `CROSS_DEVICE=1<<2`.
- `M:src/virtio/vulkan/vn_renderer_vtest.c:691-725` maps Vulkan host-visible
  memory to `MAPPABLE`, external-handle requests to `SHAREABLE`, and dma-buf
  external-handle requests to `CROSS_DEVICE`. A nonzero device-memory object ID
  is used as the `HOST3D` blob ID.
- `M:src/virtio/vulkan/vn_renderer_vtest.c:628-670` maps the returned fd with
  `MAP_SHARED`. Its comment explicitly calls treating dma-buf mmap and
  `vkMapMemory` as equivalent a wrong assumption. Export-to-dma-buf simply
  duplicates the saved fd for a shareable blob. A plain shm fd must never be
  advertised as a dma-buf through that operation.
- `V:vtest/vtest_renderer.c:439-471` implements fd transfer with `sendmsg` /
  `SCM_RIGHTS`. `V:vtest/vtest_server.c:405-424` creates and binds an AF_UNIX
  stream socket. The client chooses `VTEST_SOCKET_NAME` at
  `M:src/virtio/vulkan/vn_renderer_vtest.c:980-1003`.

### Command/reply/ring memory is already ordinary shared memory

- `M:src/virtio/vulkan/vn_renderer_vtest.c:771-812` requests a mappable blob
  with blob ID zero, receives its fd, mmaps it shared, then closes the fd.
  `:1013-1015` chooses `HOST3D` for this shared-memory allocation path.
- `V:src/venus/vkr_context.c:275-306` creates blob-zero backing with
  `os_create_anonymous_file`, mmaps it, and returns a `VIRGL_RESOURCE_FD_SHM`
  blob. This allocation is not a `VkDeviceMemory` export.
- `V:src/mesa/util/anon_file.c:95-126` documents SCM_RIGHTS sharing and uses
  `memfd_create` on Linux or `shm_open(SHM_ANON, ...)` on FreeBSD. Thus upstream
  already has a relevant POSIX shared-memory primitive; it is not proof that
  GPU-accessible Vulkan device memory is backed by it.

### Device memory is not the same shared-memory path

- `V:src/venus/vkr_device_memory.c:246-259` translates private
  `VkImportMemoryResourceInfoMESA` into a Vulkan fd import.
- `V:src/venus/vkr_device_memory.c:267-360` forces host-visible allocations
  toward dma-buf/opaque-fd export, or externally allocated dma-buf import via
  GBM/udmabuf. `:363-386` records valid fd types. The comment at `:267-276`
  acknowledges the specification problem of binding external memory to
  non-external buffers/images. There is **no external-memory-host import
  alternative** in this release's allocation path.
- `V:src/venus/vkr_physical_device.c:193-241` queries dma-buf/opaque-fd
  exportability and selects GBM/udmabuf fallbacks. Those fallbacks still need
  dma-buf support; they do not solve PS5's no-fd case.
- `V:src/venus/vkr_device_memory.c:499-615` exports a device-memory blob.
  `:530-564` chooses dma-buf or opaque-fd and otherwise reports
  `mem is not exportable`; `:582-593` calls `vkGetMemoryFdKHR` unless GBM or
  udmabuf already supplied a dma-buf. `CROSS_DEVICE` requires dma-buf.
- `V:vtest/vtest_renderer.c:1349-1447` decodes the blob request and exports
  `HOST3D` resources. At `:1415-1420` vtest accepts only DMABUF or SHM fd types,
  **rejecting OPAQUE**. It sends the accepted fd at `:1435-1443`.
- `V:src/virglrenderer.c:1328-1343` preserves the resource fd type when
  exporting a blob; it does not convert opaque Vulkan fds into shm fds.
- `V:src/venus/vkr_allocator.c:219-223` separately hard-requires
  `VK_KHR_external_memory_fd` for its opaque-fd mapping allocator. That is not
  an fd-free fallback for vtest; the vtest export restriction above remains.

Therefore it is imprecise to say “vtest uses shmem, so it will work unchanged.”
Blob-zero transport memory is shmem; host-visible Vulkan device-memory blobs
are exported external GPU memory in the unmodified renderer.

## Host Vulkan requirements: hard gates versus functional needs

There is **not** a universal vkr instance-creation requirement for all Linux
external-fd extensions:

- `V:src/venus/vkr_instance.c:109-123` rejects guest instance extensions and
  requires host Vulkan **1.1**; optional validation adds its own layer/debug
  extensions at `:145-152`.
- `M:src/virtio/vulkan/vn_instance.h:21` defines
  `VN_MIN_RENDERER_VERSION=VK_API_VERSION_1_1`.
  `vn_instance.c:73-107` and `vn_physical_device.c:1484-1512` enforce it for
  renderer instance/device versions. `vn_instance.c:174-185` also checks the
  negotiated protocol XML version.
- `V:src/venus/venus-protocol/vulkan_core.h:72-75` pins renderer protocol
  headers to Vulkan **1.4.307**. Mesa's newer API headers do not imply the wire
  peer supports every newer command/extension.
- `V:src/venus/vkr_device.c:130-155` appends
  `VK_KHR_external_memory_fd`, `VK_EXT_external_memory_dma_buf`, and
  `VK_KHR_external_fence_fd` **only when detected**. The physical-device
  extension filtering is at `V:src/venus/vkr_physical_device.c:245-303`.
- `V:src/venus/vkr_queue.c:31-40` attaches an export-fence create structure
  only when external-fence-fd support exists. Ordinary Vulkan fence completion
  is available otherwise; external fence fds are not a global hard gate.
- `M:src/virtio/vulkan/vn_renderer_vtest.c:879-910` advertises no external
  sync and no dma-buf import for vtest. It requires the renderer's blob-zero,
  wait-sync and multiple-timeline protocol capabilities.
- `V:src/venus/vkr_renderer.c:66-69` requires internal thread-sync and
  asynchronous-fence-callback renderer flags. These are virglrenderer flags,
  not Vulkan device extensions.

The **functional memory requirement** is stricter than instance creation:
without an exportable/importable fd path, upstream cannot expose ordinary
host-visible application Vulkan memory to Venus. The proposed replacement
would instead require host `VK_EXT_external_memory_host`, suitable host-visible
memory-type bits, alignment and coherent CPU/GPU access. No implementation here
has established that this replacement meets those constraints on PS5.

## SHM_ANON + host-pointer import hypothesis

The minimal protocol-preserving variant considered was **server-owned memory**:

1. For host-visible allocations that would otherwise need fd export, create an
   ordinary shared object (`memfd` on host; `SHM_ANON` on PS5), size it and map
   it in the GPU-owning process.
2. Meet `minImportedHostPointerAlignment`; query
   `vkGetMemoryHostPointerPropertiesEXT` and check the requested memory type.
   Import the server's mapped pointer with
   `VkImportMemoryHostPointerInfoEXT` / `HOST_ALLOCATION_BIT_EXT` in the host
   `vkAllocateMemory` call.
3. Retain mapping and fd until the corresponding Vulkan memory is actually
   freed, including context/device destruction and error paths.
4. When vtest creates the associated non-shareable device-memory blob, return
   a duplicated **SHM** fd. The existing client mmap then refers to the same
   pages without `vkGetMemoryFdKHR`, dma-buf or client direct-memory use.
5. Do not offer dma-buf, cross-device or general external-memory export for
   that resource. These semantics cannot be fabricated from a shm fd.

**[INFERENCE]** This could avoid a client-side wire change because the current
blob response already transports an fd and vtest accepts SHM. It does not remove
fds from the IPC protocol, only Vulkan external-memory fd extensions.

For **client-provided** SHM_ANON pages, the existing `CREATE_BLOB` request has no
incoming-fd slot. A real client-to-server import operation and resource identity
would be needed, and Vulkan allocation would have to use those pages before
binding resources. Sending a raw client virtual address would be incorrect:
only the server's own mapping address is importable in the server Vulkan device.
No such client-provided-memory operation was implemented here.

Important unresolved constraints:

- Host-import memory-type compatibility cannot be assumed merely from support
  for `VK_EXT_external_memory_host`.
- Import size/alignment, memory lifetime after `vkFreeMemory`, allocation
  failure cleanup, client disconnect and whole-device destruction need review.
- GPU/CPU coherence and visibility are not established by a CPU-only IPC test.
  vtest's no-op flush/invalidate behavior is not a general non-coherent-memory
  solution (`M:vn_renderer_vtest.c:619-625` for flush).
- The upstream external/non-external resource binding specification caveat
  remains relevant to a host-import implementation; it cannot be omitted from
  correctness review just because upstream already has an analogous issue.
- PS5 anonymous-private host-pointer GPU access does not prove host-pointer
  GPU access to cross-process SHM_ANON pages. No such console GPU probe was run.

Existing console IPC evidence is narrower and useful:
`probes/RESULTS.md:14-22,34-67` records separate-payload SCM_RIGHTS and full
bidirectional 32-MiB SHM_ANON CPU coherence. `:97-107` records the broken
`F_DUPFD_CLOEXEC` behavior. The production descriptor shim must cover every new
server/client binary; trusting successful CLOEXEC flags is unsafe on this PS5.

## Wayland presentation: client-side WSI, not server VideoOut

- `M:src/virtio/vulkan/vn_wsi.c:131-185` initializes common Mesa WSI and
  selects its software-device transport option when the renderer lacks
  dma-buf support. This is not a request to execute Vulkan shaders in the
  client; Vulkan operations still go through the Venus renderer.
- `M:src/virtio/vulkan/vn_physical_device.c:1016-1054` bases Venus external
  memory support on the renderer's dma-buf extension.
- Existing repository patch
  `deps/mesa/patches/0001-wayland-hardware-shm.patch:35-65` binds `wl_shm`
  even for hardware devices and selects shm when the compositor lacks dma-buf.
  `:91-104` selects CPU-image transport and reserves direct shm host-pointer
  import for the software-device case. `:105-124` waits for completion before
  the CPU consumes mapped image data.
- `M:src/vulkan/wsi/wsi_common.c:3588-3617` maps image-to-buffer staging
  memory and selects the buffer-blit path unless linear-image handling is
  requested. `:2893-2900` contains the patched CPU-consumption fence wait.

**[INFERENCE]** For a no-fd Venus renderer, presentation could therefore use a
GPU-produced image, host-visible staging backed by the proposed shared memory,
CPU consumption/copy in client WSI, and an ordinary Wayland wl_shm buffer sent
to ps5wl. The client and compositor may use different shared objects; zero-copy
presentation is not established or required by the research. No Venus
presentation run confirmed the exact path, image correctness or synchronization.
Existing direct-lavapipe cube evidence in `clients/vkcube/README.md:74-87` is not
Venus evidence and must not be relabelled.

## Embedding issue: a worker thread alone does not stay in the BigApp

The intended process-budget observation supplied by the coordinator is that
plain elfldr clients have no direct-memory budget, while foreground compositor
BigApp owns the usable pool. A GPU service therefore must execute Vulkan in
that process, not simply launch an ordinary server payload.

There is a significant upstream process-boundary trap:

- `V:vtest/vtest_server.c:301-304` sets both VENUS and RENDER_SERVER flags.
- `V:src/proxy/proxy_server.c:88-115` first asks for a supplied server fd;
  without one, `:39-85` **forks and execs** `virgl_render_server`.
- `V:server/main.c:9-25` explains that worker threads are threads of the
  render-server process. `-Drender-server-worker=thread` does **not** embed
  that render-server process in the compositor.
- `V:server/render_server.c:100-171,209-220` is an argc/argv + getopt entry
  point; embedding it naively in a second thread would also introduce global
  getopt state and lifecycle concerns.

A possible interface discussed with Ps5Backend was a compositor-linked
`gpu-server` library with a start/stop boundary and socket
`/system_tmp/ps5wl-vtest`. No library/header or compositor callsite was written.
An in-process render-server endpoint supplied through the existing server-fd
callback is a candidate, not an approved solution. It would need ownership of
thread startup, endpoints, context workers, shutdown and failure propagation;
using the existing fork fallback would miss the actual budget requirement.

No compositor files were edited. Ps5Backend acknowledged ownership boundaries
and required host/protocol evidence and coordinator approval before integration.

## Build research and GL dependency issue

- Mesa Venus build input is `-Dvulkan-drivers=virtio`, with Wayland enabled for
  this use. `M:src/virtio/vulkan/meson.build:125-146` includes vtest on
  non-Windows, adds virtgpu only for KMS/DRM systems, and includes Wayland WSI.
  `:157-168` builds `libvulkan_virtio` as a shared library.
- The client needs the Venus ICD plus Wayland/runtime support, not RADV's PS5
  winsys or direct-memory allocator. **[INFERENCE]** Its normal vtest path can
  run without allocating client-side GPU memory. A PS5 build was not attempted.
- The pinned Mesa preparation and patch convention is
  `deps/mesa/build.py:51-64`; shared sources should not be repurposed or
  reconfigured under another agent's active build. The experimental recipe
  uses its own `build/gpu-server/mesa` source area.
- `V:meson.build:85` requires libepoxy unconditionally. `V:src/meson.build:34-45,
  141-162` compiles the GL vrend sources and links epoxy even when runtime
  `--no-virgl` will be used. That runtime switch is not a build-time Venus-only
  configuration. `V:src/virglrenderer.c:28,46-47` includes epoxy/vrend headers.
- libepoxy 1.5.10 was built with `-Dglx=no -Degl=no -Dx11=false -Dtests=false`.
  This produced an epoxy dispatch library without adding host distro GL/X11
  dependencies. It does not supply a PS5 GL implementation; vtest would still
  run in `--no-virgl` mode.
- `V:meson.build:337-359` enables Venus/render server, supports dynamic Vulkan
  loading, and uses epoll-shim on FreeBSD. `:383-389` selects worker type.
- `V:src/venus/vkr_library.c:39-69` originally dlopens `libvulkan.so.1` or
  `libvulkan.so` and resolves `vkGetInstanceProcAddr`. Host lavapipe exports an
  ICD resolver (`vk_icdGetInstanceProcAddr`); the experimental patch adds the
  existing project `PS5WL_VULKAN_LIBRARY` convention and ICD-resolver fallback.
- `build/ps5/cross.ini:2-3` selects the repository compiler wrappers.
  `cross/pkg-config:6-10` forcibly confines lookup to the normal PS5 sysroot.
  **[INFERENCE]** An isolated new prefix in the experimental recipe will need
  a reviewed cross/pkg-config arrangement; environment overrides alone do not
  change that wrapper. This was noticed but not implemented before the stop.

## Observed builds and exact non-results

All build attempts were inside `env/run`; no console tool was invoked here.

1. Host libepoxy 1.5.10 configured, compiled and installed successfully under
   `build/gpu-server/host/sysroot`. The completed install output is in session
   artifact `artifact://564` and subsequent build outputs.
2. Initial virglrenderer builds encountered real portability failures with the
   pinned host glibc/Clang 23.1.1 combination:
   - `artifact://564`: bundled C11 `once_flag` / `call_once` conflicted with
     glibc declarations.
   - `artifact://567`: native-C11 substitution exposed missing pthread
     declarations; TGSI `memchr` assignment discarded const.
   - `artifact://570`: `vtest/threadpool.c` lacked an explicit stdlib include.
   - `artifact://577`: native thread substitution lacked upstream's private
     `_MTX_INITIALIZER_NP` macro.
3. The last build (`env/run python3 gpu-server/build.py host --upstream`,
   job `bg_222`) **did complete the host virglrenderer/vtest links and install**
   after the experimental portability/loader patch. Its output includes:
   `Linking target vtest/virgl_test_server`,
   `Linking target server/virgl_render_server`, and installation of both.
   This invocation omitted the host-pointer-memory patch; it is not evidence
   that the replacement memory implementation compiles.
4. That same job was canceled immediately on the coordinator's stop message.
   At cancellation it had applied existing Mesa patches and the experimental
   lavapipe constraint patch, then entered Meson setup for the private
   `virtio,swrast` Mesa build. No completed Venus ICD or constrained lavapipe
   build was observed. Cancellation and captured output are available at
   `proc://bg_222` in this session.
5. `gpu-server/smoke.py` was **never executed**. There is no reproduced runtime
   baseline failure, no no-fd presentation log, no pixel/readback result and
   no established protocol-version compatibility run for this Mesa/vkr pair.
6. No PS5 compilation, upload, deployment, console GPU action, fork experiment,
   process inspection or log pull was performed by this assignment.

At the subsequent coordinator console-down notice, there were **no owned
console jobs or log pullers to cancel and no last console log lines held here**.
The only owned active job was the host build already canceled above. The
coordinator reported the console outage after another experiment; these notes
have no independent console observation of its cause.

## Unreviewed partial code left in place by instruction

These files are **not reviewed, not accepted, and not safe deployment inputs**:

| File | Partial intent / limitations |
| --- | --- |
| `gpu-server/build.py` | Isolated pinned epoxy/virgl/Mesa build experiment; host baseline got through virgl install only. PS5 isolation, cross dependencies and end-to-end outputs remain unproven. `--upstream` means no host-pointer patch, not pristine upstream: portability and direct-ICD loading patch still applies. |
| `gpu-server/smoke.py` | Unexecuted host harness for private headless ps5wl, vtest, and existing cube; expects 120 frames/commits and no-fd markers. It does not yet establish rendered image correctness, and its baseline expectation has not been tested. |
| `gpu-server/patches/0001-native-linux-threads.patch` | Experimental host portability plus direct-ICD loader changes. Compiled in the final host virgl invocation. Native mutex representation assumption and portability need review. |
| `gpu-server/patches/0002-host-pointer-memory.patch` | Experimental server-owned shared-memory allocation/import/export path across vkr memory/physical-device/device code. **Never compiled or run.** Alignment arithmetic, lifetime on every teardown path, import restrictions and resource binding semantics remain unreviewed. No client-provided SHM operation is present. |
| `gpu-server/mesa-patches/0001-lavapipe-no-external-fd.patch` | Experimental `PS5WL_NO_EXTERNAL_FD` host-driver extension masking. Patch application was observed; no completed constrained driver build or runtime extension enumeration was observed. |

Generated source edits also remain in
`build/host/sources/virglrenderer-1.2.0` and private generated sources/artifacts
remain under `build/gpu-server/`. They are disposable research state, not
additional checked-in source pins. No compositor integration, public server
API or PS5 service binary was implemented. The coordinator requested a separate
proper plan/review pass; this document deliberately does not prescribe one.

## Approved G1 implementation

The live build is `env/run python3 gpu-server/build.py host` (or `host
--sanitize`). It verifies the pinned virglrenderer archive and applies
`core/patches/0001-in-process-host-memory.patch` to a private generated tree
under `build/gpud/sources/`. Patch changes invalidate that generated source
cache. `meson.build` compiles vkr and its small Mesa utility dependencies
directly: no vrend, libepoxy, proxy, upstream vtest server, render-server binary,
fork or exec path is linked.

`include/ps5wl_gpud.h` is the compositor boundary. The front ends share the
renderer registry, while every accepted vtest connection has its own thread.
Listening sockets are nonblocking and a private wake pipe stops each accept
loop without relying on shutdown of a listening socket. vtest implements only
the approved Venus v4 commands; other commands or malformed lengths disconnect
that client. The actual pinned protocol has MAX_TIMELINE_COUNT=1 and
HAS_TIMELINE_SYNCOBJ=2; there is no HOST_COHERENT_DMABUF_BLOB enum in that pin.
The server returns zero/unsupported for unrecognised parameters and advertises
64 pipe-backed timelines, not DRM syncobjs.

Host-visible allocations import server-created ordinary shared pages, rounded
to at least 16 KiB and aligned to the host import requirement. A temporary
logical-device query determines the importable memory-type mask before memory
properties are advertised. Both base memory-properties replies and Properties2
replies use that same mask. The memory-mask unit test includes a fake second
host-visible type that is not importable. Device-memory blob exports carry SHM,
never a fabricated dma-buf. Each exported resource owns a separate server
mapping, so its lifetime is independent of vkFreeMemory; the Vulkan allocation
owns the imported mapping and SHM descriptor until Vulkan memory destruction.
The host-memory quota follows those backing pages: freeing an exported Vulkan
allocation transfers its existing charge to the retained resource, and the
charge is released only when that resource is unreferenced. Reusing a guest
Vulkan object ID cannot overwrite an earlier retained resource's charge.
Actual Vulkan fd-export call sites are counted in the shutdown log.

Every sync wait owns a fresh pipe pair. Callback signalling and timeout handling
write at most one byte, retaining the server read end until after the write so
a dead client cannot raise SIGPIPE in the compositor. Asynchronous fence
callbacks do not hold the shared core registry lock across front-end code.
Shutdown disconnects both front ends and shares one caller-specified drain
deadline; timeout returns -EBUSY without finalizing vkr or freeing live mappings.

`env/run gpu-server/tests/vtest-cube --sanitize` orchestrates the private
headless compositor, an independent **test host process with an embedded gpud**
(threads only), and Venus cube clients using the host no-external-fd lavapipe
variant from `deps/mesa`. It requires 120 Wayland shm presents, two concurrent
clients, pipe/sync protocol regressions, malformed-client/stalled-peer
isolation, zero measured Vulkan fd exports, and SHM fd/mapping counts returning
to baseline after a killed client. Logs are retained under
`build/gpud/logs/{host,sanitize}`; no console action occurs in this harness.
Both normal and ASan/LSan/UBSan native suites have passed: single 120-frame
client, killed-client cleanup, and two simultaneous 120-frame clients, with
zero measured Vulkan fd exports. SHM descriptor/mapping counts were `(0, 0)`
at baseline, `(12, 22)` with the victim active, and `(0, 0)` after its death in
both variants. Sanitizer checking used leak detection without suppressions or
driver preloading. The render regression separately passed a 1 MiB quota test:
a retained 640 KiB exported resource rejects another 640 KiB blob after
vkFreeMemory, and permits it after RESOURCE_UNREF.

The sanitizer run reproduced two pinned-vkr lifetime/arithmetic defects now
fixed by the live patch: signed `1 << 31` in extension-mask construction, and
missing encoder/decoder finalization in `vkr_ring_destroy` (per-ring temporary
decoder pools leaked across client teardown). The post-vkFreeMemory blob alias
is also exercised by the render-protocol test, which writes a Venus reply
through the still-live resource after freeing the Vulkan allocation.

PS5 compile/link uses `env/run python3 gpu-server/build.py ps5`, including the
repository `cross/bin/prospero-clang` compatibility wrappers. The static archive,
header and `lib/pkgconfig/ps5wl-gpud.pc` install in `build/ps5/sysroot`.
The PS5 builder writes `libps5wl-gpud.a.source-receipt.json` beside the archive:
it records the archive SHA-256, build settings, and SHA-256 of each local GPU
source, pinned upstream/patch input, and staged renderer source. Compositor and
installer builds verify the complete receipt, including the requested HOST3D,
trace and profiling switches, and refuse missing, stale or mismatched archives;
rebuild gpud before packaging after any source or profile change. A tested
OpenGL 4.6 desktop requires `gpu-server/build.py ps5 --host3d`, then
`PS5WL_GPUD_HOST3D=1 compositor/build.sh ps5` and
`make -C launcher ps5wl-install-desktop.elf GPU_HOST3D=1`. Without those
matched settings the safe default intentionally clears guest buffer storage
and exposes OpenGL 4.3, not 4.6. The compositor records its linked GPUD
archive SHA beside the payload, and the installer rejects a payload built
against any other archive. The installer retains the source manifest and its
SHA-256 next to its ELF.
The PS5 Vulkan library default is `/data/ps5wl/libvulkan.so.1`, overridable with
`PS5WL_VULKAN_LIBRARY`; no environment is needed in the hbldr-launched app.
PS5 logger messages use the compositor's ps5log path. The console defaults to
**1 GiB charged HOST_VISIBLE bytes per context**, 3 GiB device-local bytes per
context and 64 concurrent GPU contexts; neither byte limit reserves backing.
The 1 GiB host admission limit budgets the 512 MiB pinned Venus direct pool
plus up to 512 MiB flexible-SHM fallback; the latter is a policy ceiling, not
a measured free-flexible-memory guarantee. The 3 GiB device-local limit reflects
the 12 GiB direct range after the 8 GiB guest donation and 512 MiB Venus pool,
leaving 512 MiB for RADV/VideoOut/virgl and other direct allocations. Actual
pool exhaustion, SHM mapping and RADV allocation may fail below these limits;
quota acceptance never fabricates Vulkan backing. Both explicit per-context
byte overrides remain authoritative. Host defaults remain 512 MiB host,
1 GiB device-local and 32 contexts. Venus normally submits vkAllocateMemory
asynchronously (`vn_device_memory.c`); a vkr allocation refusal is not in
general a synchronous error returned to the stock guest. The native
`tests/gpud-quota.c` fixture exercises 160 device-local 8 MiB reservations
(1,280 MiB), 128 host-visible 8 MiB reservations, overrides, release and
overflow without allocating Vulkan/physical memory.

Allocation accounting includes blob-zero transport SHM. The Vulkan object-table limit is 524,288 objects per
context, rather than 65,536: a stock D3D12 descriptor workload retains two
sets of 65,536 image views and two sets of 65,536 buffer views concurrently,
in addition to readback resources. The enlarged limit remains finite to
bound server object metadata independently of Vulkan allocation quotas.
These host/build results do not establish PS5 shared-memory GPU import or
coherence; those remain subject to the console experiment gates in PLAN.md.

Context lifecycle logs include the active-context count and the resource and
host/device quota charges discarded after vkr teardown. Those discarded charges
include transport blobs and resources retained past `vkFreeMemory`; they are
not leaked-byte measurements. Actual SHM descriptor/mapping release remains
independently measured by the host killed-client regression. Quota rejection
logs identify the context, memory class, used/requested bytes, limit and object
count without changing the rejection policy.
PS5 client close records the socket's last command, command count, byte count,
poll/recv/handler reason, staging quota, resources and sync/wait counts.
`POLLHUP` with buffered readable data drains the command before EOF so its
reply is not lost. Shutdown bounds the listener and render-client drains; a
renderer still cleaning up at the deadline retains its owned mappings rather
than freeing them while a GPU worker can still dereference them.

`gpu-server/tests/vtest-cube --sanitize --full-hd` raises presentation coverage
to 600 frames at 1920×1080, including the killed-client and concurrent-client
cases, with separate `sanitize-full-hd` logs. The `--ps5-constraints` host
fixture uses 128 MiB/context and a **historical two-context** admission cap
to exercise quota rejection; production PS5 now permits 64 contexts.
It keeps separate `sanitize-ps5` logs. This is a diagnostic reproduction
configuration: lavapipe's single host-visible memory type charges optimal
images against the host quota too, unlike PS5 RADV's device-only image memory.
A full-HD lavapipe cube may therefore correctly run out of host quota.
`deps/mesa/tests/vtest-quota.py` regression requires the OOM reply and successful
allocation recovery on the same context, rather than hiding that difference by
raising the console quota.

Forced client-EOF and server-stop teardown is guarded by
`core/patches/0002-safe-teardown.patch`. Both generated host and PS5 configs set
`ENABLE_RENDER_SERVER_WORKER_THREAD=1`: the previous path did call
`vkDeviceWaitIdle`, but that call had no deadline. The guard runs it on a
dedicated thread with a 2000 ms bound, logging entry, worker mode, result and
duration. A sentinel fence appended to every queue must also be signalled,
covering preceding fence-less submissions and timeline operations; outstanding
queue-sync fences must be complete too. No imported mapping or Vulkan device
is destroyed before these checks succeed.

A timeout or non-idle result wedges gpud and roots the entire context, imported
SHM, Vulkan objects, device and DSO until process exit/LoadExec. New contexts and
submissions are refused, retained-resource unrefs cannot unmap those pages, and
stop returns `-EBUSY`. Front-end callback registrations are drained and disabled
before teardown so retained queue threads cannot touch a freed client.
`env/run python3 gpu-server/tests/safe-teardown.py --sanitize` compares an idle
client with a real Venus queue submission waiting on an unsignalled timeline
semaphore. Both clients are killed without Vulkan cleanup; the pending case
requires bounded quarantine, unchanged imported SHM mappings and refusal of a
new context. It uses no fake driver or sanitizer suppression.
The regression failed against the previous ASan core because pending-work EOF
teardown did not reach a bounded wedge result within four seconds. With the
guard, ASan/LSan/UBSan passed: idle teardown took 41 ms and released all five
SHM mappings and the lavapipe DSO; pending teardown took 2.010 s and retained
all five mappings and the DSO, refused a new context, and returned the expected
wedged stop status. No console execution is part of this regression.

## PS5 host-side hardware GL

The guest's virgl1/virgl2 contexts are backed by **host** virglrenderer 1.2.0,
whose EGL surfaceless OpenGL driver is Mesa Zink over the PS5 RADV. The PS5
build pins Mesa's RADV, Zink, EGL, desktop GL and libepoxy; it neither installs
guest Zink nor advertises virgl when `virgl_renderer_init`/the actual capset
fails. The Venus Vulkan context and virgl GL contexts use one gpud archive,
sharing the pinned renderer's global tables, not a proxy or a second renderer
with colliding object IDs. Venus-generated blobs use the upper half of the
32-bit resource-ID range, leaving lower-half IDs to the guest virgl device.
The cross-capset `0x100 RESOURCE_IMPORT` message brings a Venus HOST3D
shared-memory descriptor into a virgl context under its existing high-bit
resource ID; the renderer owns the received descriptor after import, and each
virgl context holds a separate ref. `core/patches/0022-vrend-venus-shm-texture.patch`
materializes a supported linear RGBA/BGRA/XRGB image as a GL texture and
refreshes changed bytes at source use. This requires the matching core
cross-capset import path; merely installing gpud's patch does not make a
Venus-presented guest image visible to the compositor.

On PS5, Venus' external DMA_BUF/SHM images have only the host-pointer-importable
memory type (type 5 in the measured RADV memory table). The guest's stock Mesa
WSI requires `DEVICE_LOCAL` for its prime image; PS5's unified GDDR6 type 5
is GPU-accessible even though RADV labels its system heap nonlocal.
`core/patches/0023-ps5-unified-import-device-local.patch` advertises the
real, host-pointer-importable type 5 as `DEVICE_LOCAL|HOST_VISIBLE|COHERENT|
HOST_CACHED`, and marks its heap device-local, without changing the host
memory-type index used for allocation/import. The change is PS5-only; the
renderer still imports SHM through the host-pointer path. Stock guests get no
environment override. Venus-to-virgl texture import also accepts Mesa/Xorg's
`DRM_FORMAT_MOD_INVALID` modifier in `0022`.

`0027-vrend-retain-untyped-on-soft-fail.patch` keeps a shared-memory resource
untyped until its GL replacement is ready. If a tiny placeholder or sampler
view allocation fails, later sampler creation retries the type; a bounded
64-handle, allocation-free list per subcontext skips unavailable views and
unbinds a stale texture instead of losing the virgl context. Normal commands
and fences remain live; the fault-injection hook is compiled out on PS5.

Stock Venus can issue `vkAllocateMemory` asynchronously and bind the returned
handle before observing a host allocation failure. `0026-vkr-alloc-failure-reason`
logs the guest memory ID, size, type, VkResult and SHM failure stage so a missing
object on later `vkBindImageMemory2` can be attributed to its actual failed
allocation, not mistaken for a graphics-context lifetime bug. These logs do not
make a rejected allocation safe for stock guests; the host must provide usable
memory rather than relying on an asynchronous error reply.

Each virgl vtest socket holds its own renderer context and references to
device-owned resources: private `0x102` creates the resource with the guest
ID and **flags**, `0x101` attaches it to a second context, and either socket
may unref/exit first without releasing the surviving context's resource.
`0x103` checks the touched-row transfer size before inline `GET`/`PUT`;
`PUT` sends exactly the declared byte count, with no alignment padding.
Private virgl backing (`0x104`) permits up to 1 GiB per resource and 4 GiB
of mapped staging across gpud, separately from the 256 MiB per-blob / 1 GiB
total HOST3D mirror limits. Transfers remain bounded to 64 MiB per wire
command. The core sends
`0x108 RESOURCE_STAGING_RELEASE` with `[id, offset_lo, offset_hi, bytes]`
only after the TO_HOST/transfer GPU fence retires; gpud returns
`[1, 0x108, positive_errno]`. Native FreeBSD backing is anonymous and uses
`madvise(MADV_FREE)` on whole interior pages without invalidating the stable
renderer iov; `MADV_DONTNEED` may discard dirty data too early. On PS5 the
foreground app's flexible memory budget is ~409 MiB for *mapped virtual
size*, so a 63 MiB anonymous backing failed even at ~92 MiB of live virgl
staging. The PS5 instead allocates each stable iov and each PULL snapshot
from 2 MiB-aligned, CPU-writable **direct memory**, as VideoOut does, after
measuring the largest contiguous available run. `0x108` acknowledges the
validated completed transfer but cannot discard those physical pages while
vrend owns the iov: direct memory is released on DETACH/UNREF, or after
the PULL has transmitted every byte for its short-lived snapshot. The pool
has only about 1 GiB left after an 11 GiB donated guest; errors log the SDK
phase/result and the measured largest run, not just the logical quota.
Owner, type and range errors do not disconnect the vtest client.
The compositor's synchronous gpud fence wait includes acquisition of both
gpud locks in its 200 ms deadline; contention returns `-ETIMEDOUT`, never
optimistic success or an unbounded main-loop heartbeat stall.

Nonzero virgl ring indexes are refused; `SUBMIT_CMD2` ring zero creates
real renderer context fences, whose completion signals the vtest timeline.
No software GL/Vulkan renderer is an acceptance fallback.

Virgl `SUBMIT_CMD2` runs the actual vrend decoder. A structurally valid submit
whose renderer rejects the command stream leaves the vtest socket open and
records the positive errno on **that** client; the core immediately queries
`0x109 GET_LAST_SUBMIT_STATUS` (`[0, 0x109]` → `[1, 0x109, errno]`).
Reading clears the status; the core returns `INVALID_PARAMETER` for that
submit rather than losing unrelated virgl/Venus contexts. In vrend 1.2.0 a
malformed command can poison its own renderer context (`in_error`), so a
subsequent valid submit on that *same* context still fails until the guest
recreates it. The native real-renderer `vtest-submit-status.py` tests both
the positive error and an independent client's successful next submit.

Virgl capsets 1 and 2 are generated and validated once immediately after
renderer initialization, before any guest GL context exists. Subsequent
`GET_CAPSET` replies use immutable cached bytes; there is no per-client GL
work or allocation. This matters because pinned vrend 1.2.0 queries MSAA
support by temporarily binding an FBO and then incorrectly binding FBO zero:
regenerating capset 2 while another client's draw context is current would
invalidate its next `CLEAR`/draw. Cache failure keeps virgl fail-closed; the
cached storage is released only after all client workers drain at shutdown.

The Zink host's renderer string can name its Vulkan driver `MESA` in
uppercase. Pinned vrend's case-sensitive Mesa renderer heuristic would then
omit `VIRGL_CAP_ARB_BUFFER_STORAGE` despite real host `GL_ARB_buffer_storage`,
holding the stock guest's OpenGL core and compatibility versions at 4.3.
Patch `core/patches/0020-vrend-recognize-zink-buffer-storage.patch` recognizes
Zink only with the Mesa GL vendor, and preserves vrend's host-extension and
external-blob guards.
The PS5 build defaults to `PS5WL_GPUD_HOST3D=0`: gpud omits its seven-word
blob handler and clears the buffer-storage cap from its immutable reply,
because the GPU server cannot serve that capability without the coherent
HOST3D path. `gpu-server/build.py ps5 --host3d` enables both only after its
complete renderer/core pair is proven. Ordinary Venus six-word blobs and
hardware virgl OpenGL 4.3 work unchanged in the default build.

Guest 4.5 additionally requires a real host-visible,
coherent HOST3D buffer: the core sends the guest's resource ID as a seventh
`RESOURCE_CREATE_BLOB` word, and gpud returns a SHM descriptor for that ID.
The gpud holds vrend's persistently mapped GL buffer, a SHM mapping and a
bytewise changed-value shadow (256 MiB per blob, 1 GiB total across all
three copies, matching the core's 256 MiB resource cap). A 192 MiB buffer
and a second smaller live buffer therefore fit; a refusal logs size, context,
live mirror charge and the failed stage. The GL buffer is zeroed once after
mapping so its initially
undefined contents match SHM and shadow. Gpud merges guest writes before
submit and completed GPU writes back into SHM before retiring the fence.
The guest never maps a fake dma-buf
and failures return `[0, errno]` without dropping the other GL contexts.
`core/patches/0021-vrend-persistent-buffer-transfer.patch` reuses the first
GL buffer mapping during transfer PUT/GET and unmaps it only at final release;
the pinned vrend otherwise double-maps and invalidates guest-visible memory.
The native FreeBSD stand-in exercised GL draw, GPU copy, both transfer
directions and resource lifetime through the seventh-word blob protocol.
No forced guest GL version or software fallback qualifies.

The PS5 gpud initializes vrend with EGL, surfaceless and thread-sync flags,
**not** `VIRGL_RENDERER_USE_EXTERNAL_BLOB`: Venus exports ordinary SHM
through its separate host-pointer path. Upstream `virgl_test_server` sets
`USE_EXTERNAL_BLOB` by default, which intentionally suppresses the buffer
storage cap even with this patch. A native VM stand-in validating the PS5
path must omit that flag without weakening vrend's guard.

On PS5, the virgl renderer's blocking GLsync completion thread uses a
nonblocking pipe rather than unavailable eventfd to wake the gpud socket
thread. The latter invokes `virgl_renderer_poll()` on its read-FD event,
or after a **sleeping** 20 ms timeout only while fences remain outstanding
in case a wake is lost. Monotonic `sync-wait-return` and `fence-retire`
records identify a fence's GPU signal-to-guest-notification latency.
Guest `vkcube-wayland` first-present diagnostics are confined to the
separate benchmark image: an explicit Vulkan layer logs create/acquire/
submit/present entry and exit; RADV-PS5 logs the export's actual pending
and sequence state before and after the blocking semaphore wait.

Stream TRANSFER3D cannot use inline GET/PUT socket buffers as persistent
renderer backing. Private `0x104` attaches per-resource staging (the PS5 core
caps each guest resource at 256 MiB; the host's pool and small-anonymous quotas
are tighter), `0x105` detaches it, and `0x106` mirrors exact (unpadded)
guest bytes to that staging before TO_HOST. After an asynchronous FROM_HOST,
the guest must wait on an explicit SUBMIT_CMD2 sync point before `0x107` copies
the completed staging back; each PUSH/PULL is capped at 64 MiB. Staging lasts
until the last context reference drops and never aliases guest RAM directly.
The patched renderer exports an EGL fence only for ctx0 implicit fences, not
for per-context timeline fences, which otherwise deadlocked Zink.

EGL client API selection is thread-local: the initializing thread's desktop-GL
`eglBindAPI` does not carry to gpud's other client workers. Each renderer
context creator rebinds the configured API before `eglCreateContext`, including
externally provided displays. On native FreeBSD, this eliminated the second
worker's GLES-versus-GL `EGL_BAD_MATCH`; the mixed virgl1/virgl2/Venus probe
then passed both stream-transfer directions and two timeline fences.

FreeBSD VM regressions exercised native 2D scanout textures under exact
`SCANOUT|SHARED|SAMPLER_VIEW|RENDER_TARGET` bind flags for six stock formats:
sampler-view creation, render-target FBO completeness, and writer/reader
transfer and fencing passed. The PS5 has admitted virgl contexts and drawn
Xorg glamor through Zink over RADV, but whole-session hardware GL still
requires the core to mirror dumb 2D buffers to the renderer (Xorg's missing
resource 2 caused ctx loss); no software GL/Vulkan fallback qualifies.

For the PS5 Wayland/KWin route, `core/patches/0022-vrend-venus-shm-texture.patch`
imports Venus HOST3D SHM images into vrend textures by resource ID.
`0024-vrend-wayland-r10g10b10x2-soft-layout.patch` also accepts KWin's
plain 32-bit `R10G10B10X2_UNORM` (format 308, 500×500, stride 2048,
`DRM_FORMAT_MOD_INVALID`). Unsupported non-linear modifiers produce a
quota-charged cleared texture rather than reading invalid SHM or losing the
whole context. In the native Plasma Wayland VM, WaylandBridge measured eight
more imports, zero import errors/context losses, and 1174/1174 completed
fences; PS5 hardware behavior still needs its own run.

## R4r pre-donation virgl staging pool

The PS5 compositor calls `ps5wl_gpud_prepare_virgl_staging_pool()` on its main
thread **after** native VideoOut, Zink/vrend initialization and virgl capset
preflight, but **before** asynchronous guest attachment, 11 GiB donation and
BOOT. A failure returns negative errno and the hardware-virgl session must not
BOOT. Native host gpud and the separately frozen no-direct-memory A/B binary
retain their prior behavior.

Preparation queries the largest 2 MiB-aligned direct-memory run in physical
**offsets** `[0,1 GiB)`; donor offsets `[1 GiB,12 GiB)` remain untouched.
It selects `min(256 MiB, largest_low_run - 512 MiB - 64 MiB)`, rounded down to
2 MiB, and refuses less than 64 MiB. The 512 MiB term is a contiguous low
RADV floor, the additional 64 MiB is a VideoOut margin; neither is a measured
free page-table-node count. The allocation uses SDK direct type 12, CPU
read/write protection `0x03`, flags zero, a single 2 MiB-aligned physical
extent and a single lifetime mapping. Startup logs each SDK query, allocation
and map **before and after** the call (including calling thread, offset, size,
VA/physical alignment); it queries again after mapping and refuses less than
512 MiB largest contiguous low remainder. A 256 MiB 2 MiB-leaf mapping has
at most 128 leaf pages, not a measured page-table-node consumption. No
partial `mprotect`, unmap, remap or MADV_FREE touches this mapping.

Virgl staging prefers the mutex-protected, coalescing 16 KiB-granularity direct
pool for resources at least 8 MiB; smaller resources prefer anonymous `mmap`.
The 160 MiB aggregate anonymous limit applies to every anonymous fallback,
including large resources. An anonymous quota refusal or `mmap` ENOMEM tries
the direct pool even below 8 MiB; pool exhaustion tries anonymous memory
subject to its quota and the actual mapping result. No client worker invokes
an SDK direct-memory function. Direct allocation spans are rounded up to 16
KiB, but only the requested bytes are attached to vrend. Quota charges occur
only after attach succeeds; detach or last-reference teardown returns the
charge to the actual allocation route exactly once. Anonymous backing alone
may use page-aligned MADV_FREE; direct backing remains pinned until teardown.
PULL sends its original single reply in chunks using at most 2 MiB scratch
from the pool. If a full 256 MiB guest backing occupies the entire pool,
only this bounded scratch falls back to the same 160 MiB small-anonymous quota;
it is freed after the reply. Each chunk is copied under the renderer lock
and sent outside it, never another 64 MiB snapshot.
The `gpu-server/tests/ps5-staging-pool.c` fixture supplies the
fake SDK with low-range verification, one map per preparation, concurrency,
66,355,200-byte backing, pool-full anonymous readback scratch, exhaustion,
coalescing and retained-on-unmap-failure assertions; the focused fake-SDK
host fixture passed.

The pool remains mapped after unsuccessful GPUD drain (`-EBUSY`), including
vrend's asynchronous cleanup. Only after all vtest workers, vrend, renderer
clients and vkr have fully drained does gpud unmap and release the **whole**
extent; a failed unmap retains its physical allocation for a later shutdown
retry. The large-resource pool does not replace the separate planned
zero-staging `ATTACH_RUNS` work.

## R4s4 backing refusal and memory accounting

Backing allocation reports the successful route and both attempted route
statuses (`-1` means not tried); if neither route works, one positive errno
reply rejects only that resource while the vtest socket and its vrend contexts
remain live. vrend's `virgl_resource_attach_iov` returns EINVAL only when an
iov was already attached, and does not mark any GL context in error; an
unbacked resource later used in an invalid guest command can still make vrend
mark that guest context `in_error`. The core frontend must not turn the attach
errno into a context-wide loss or retry the refused resource as though it was
attached.

At each backing refusal GPUD logs current tracked anonymous staging bytes,
pool free/largest span, mirror SHM and Venus owned/imported SHM mapping views.
It also samples **only its own pid's** `KERN_PROC_VMMAP` on refusal, no more
than once per second. The summed DEFAULT/SWAP virtual mapped spans include
anonymous and SHM mappings but exclude direct PHYS mappings; this is not an
SDK quota-remaining value. Cached samples carry their age, and failed or
malformed queries log `unavailable` plus errno instead of a fabricated zero.
The SDK `sceKernelAvailableFlexibleMemorySize` cannot substitute: a touched
1 GiB SHM allocation left its value unchanged (`probes/RESULTS.md:144-162`).
GPUD does not query VM maps on a periodic path or at context destruction.

The PS5 GPU-test compositor can opt in to `-Dalloc_site_profile=true`
(default off). Its existing 15 s diagnostics worker reports the ten fastest
growing live requested-byte buckets, grouped by malloc/calloc/realloc and
anonymous mmap caller/parent PCs, with module offsets where `dladdr` resolves
them. Fixed-capacity, trylock tables report missed updates instead of holding
the main loop. Linker `--wrap` covers executable and static-archive references,
**not** allocations internal to Gallium/RADV DSOs or libc; cross-DSO frees can
leave stale tracked pointers. The own-pid VMMAP sample also logs top-three
growing start/end ranges, so unexplained anonymous growth remains visible.

At virgl context destruction the remaining exact GPUD backing anonymous
charge, direct-pool occupancy and mirror SHM bytes are logged after dropping
all resource references. At Venus context destruction the remaining host
allocation charge, owned/imported mapped SHM views and their process-lifetime
high-water marks are logged separately; imported views can alias an owned
object and must not be added to physical consumption. These tracked counters
do not measure unrelated compositor allocations. The fake-SDK staging fixture
exercises both fallback directions,
quota denial and pool-lifetime invariants; the real host vrend wire fixture
forces a host `mmap` ENOMEM, checks both contexts stay usable and then
reattaches/detaches that same resource after restoring the host address-space
limit.

The vtest worker marks socket poll, recv, renderer command and teardown with
an atomic phase and monotonic timestamp. A dedicated watchdog thread sleeps
on a one-second timed condition wait, inspects fixed atomic slots and reports
non-idle phases older than two seconds. It never takes a client, registry or
vrend lock. It remains active throughout socket teardown; after clients
drain it is joined only after completion is signaled, within the drain
deadline. Normal/error/peer-EOF exits report fd, context, command and reason.
Process-fatal signals cannot safely invoke C cleanup or logging;
a blocked worker is observable through its last watchdog phase, but a
process-wide fatal signal requires the external supervisor's process record.
