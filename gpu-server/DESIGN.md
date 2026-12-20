# Venus/vtest research — draft, not a plan

**Historical research record.** The original investigation below stopped before
any Venus presentation or PS5 build. Its frozen experiments now live under
`venus-research/`; they are not the live server. The approved architecture is
`PLAN.md`, and the in-process G1 implementation is described at the end of this
document.

## Current PS5 private Venus backing

With a core that supports `LKL_CTL_DMEMPOOL / QUERY_BO`, an ordinary private
host-visible coherent Venus allocation keeps its normal RADV type and uses
native Direct memory only if its original allocation size is a multiple of
16 KiB. The original HOST3D/MAPPABLE blob size must match it exactly; only
the FD path pads backing to 16 KiB. Core registration publishes a handle,
not a descriptor. Real external handles, shared and cross-device blobs,
PRIME, VirGL and scanout do not switch backing. Transport SHM (`blob_id=0`)
is not Vulkan device memory.

The kernel moves no payload. Both views address the same pages. The BO's
native Vulkan owner and its vkr resource each hold it until destruction;
if a guest window can still reach it at disconnect, retain the backing until
the core releases the registered handle. The diagnostics worker retries
only such destroyed BOs. No application allocation quotas or pool allocator
are used.

`gpud venus backing` reports live logical `direct_blob_bytes`, `fd_blob_bytes`
(without imported aliases), cumulative `direct_refusals`, `retained_bos`
and the PS5's process-wide `flexible_available`. `host-memory:
venus_direct_bytes` is physical memory still registered with the core and
includes retained BOs; `registrations` counts BOs and `mapped` counts guest
window slots. The existing `direct_largest_free` and `direct_free_sample_bytes`
reports describe remaining physical Direct memory, not the flexible allowance.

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
  the stand-in's `0008` patch). The compositor uses the versioned
  `ps5wl_gpud_resource_ready_v1` watch rather than waiting in Wayland dispatch.
  gpud resolves the descriptor to its backing by `(st_dev, st_ino)` and
  snapshots the relevant writer fences. The watch's fd wakes the event loop
  on readiness or failure; neither grants access before the snapshot retires.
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

A sync wait's fd is readable ONLY when its points are reached: Venus' vtest renderer (`sync_wait_poll`) reads "readable" as
VK_SUCCESS, "not readable" as VK_TIMEOUT and a hang-up without data as VK_ERROR_DEVICE_LOST.  Until 2026-11-25 gpud also wrote the byte
when a wait timed out, so every unready `vkGetFenceStatus`/`vkWaitSemaphores` poll of every Venus app answered "signalled": Zink over Venus
then reset command pools that lavapipe's queue thread was still walking (SIGSEGV in `lvp_execute_cmd_buffer` after ~20 submits; the
default-off vkr instrumentation `GPUD_VKR_CMDBUF_CHECK` counted vkResetCommandPool on command buffers still pending on the host, with
no host-side guest wait in between), and any Venus app that polls could free or rewrite memory the GPU still used.  Now: a zero-timeout
wait that is not ready gets the read end of one per-connection pipe that is never written and never closed while the connection lives
(no pipe or waiting entry per poll); a finite wait owns a fresh pipe pair, is written at most once and only when ready, and after its
deadline keeps its write end open (unwritten) until its points are reached, so the guest's own poll sees VK_TIMEOUT, never a hang-up, even
if the guest thread starts that poll late; only while more than `EXPIRED_WAIT_KEEP` (256) expired entries exist are those older than
`EXPIRED_WAIT_GRACE_MS` (30 s) past their deadline closed.  The server keeps its
read end until after the write so a dead client cannot raise SIGPIPE in the compositor.  Host proof: `tests/vtest-sync-wait-timeout.py`
(pre-fix build and two mutants fail it) and `conformance/venus_gl.py` (Zink over Venus survives; pre-fix gpud dies with SIGSEGV).
Asynchronous fence callbacks do not hold the shared core registry lock across front-end code.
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

The adaptive desktop profile now enables `venus_direct_pool` by default
(`PS5WL_VENUS_DIRECT_POOL=true`); an omitted build flag must not silently turn
off its pre-donation `LKL_DMEMPOOL_EXPORT`. Confirm the startup log records
`venus-pool: core export rc=0` and `ps5: dmem pool … exported` before BOOT.
`PS5WL_MESA_CACHE_STATS=true` enables native-only Mesa disk-cache hit/miss
reporting at cache destruction; `gpu-server/build.py ps5 --submit-pc-profile`
enables bounded (32 samples/request) SIGUSR1 PC histograms for >1 s virgl
submits in a diagnostic build. Both diagnostics are off by default; neither
sets a Linux guest environment option.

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
On the six-word Venus `RESOURCE_CREATE_BLOB` wire, a refused individual blob
returns `[0, ENOMEM]` or `[0, EINVAL]` rather than closing the connection.
The core must support this refusal reply (hwgl13n or newer); an older core
interprets it as a protocol error. `tests/vtest_protocol.py` verifies the
native socket remains alive for subsequent requests, and
`tests/ps5-venus-pool.c` exercises GravityMark's three 32 MiB HOST_VISIBLE
buffers in a registered 512 MiB pool.

The Venus/virgl direct pool is not a fixed size: the 512 MiB (`VENUS_POOL_MIB`) reserved before guest BOOT is chunk 0, and a
request that fits no chunk takes another chunk (at least 128 MiB, the request when larger) from the console's remaining direct
memory, up to the core's 8 pools / 4 GiB. Growth is admitted by the `VENUS_POOL` charge, which shares the direct limit with RADV
(the RADV reserve stays untouched), exported with `LKL_DMEMPOOL_EXPORT` by the controller's ops
(`ps5wl_venus_set_ops`), and given back by `ps5wl_venus_trim` (1 Hz diagnostics worker) after 10 s fully idle; the core's
RELEASE refuses while a guest blob still maps the chunk. The slice charge is taken after the allocation and returned before the
free, so the pool charge never drops below the live slice charge. `tests/ps5-venus-grow.c` (real `gpu_budget.c`, fake SDK with a
physical-range model) covers growth, trim, deferral while busy, refusal at the direct limit, RADV coexistence, the pool cap,
concurrent growth and teardown.

A virgl connection's references to resources are found by id through the connection's hash and unlinked from a doubly linked list
(`virgl_owned_ref`, `virgl_drop_ref`): UNREF and teardown cost the same with one resource or thirty thousand (the anchor holds a
reference to every resource of every context; the old list walk made an app's exit O(n^2) under the global lock, 15,677 UNREFs at
3-7 ms freezing every GL client for 34 s). `tests/vtest-unref-scale.py`: 12,000 resources, mean per UNREF 98 us -> 12 us, flat.
Persistent/coherent GL buffers (HOST3D blobs) have no mirror: the guest-visible memory (a direct-pool slice, else an SHM mapping) is
the GL buffer's storage. vrend leaves the buffer's storage pending when the guest creates it (`pin_pending`) and gpud, after
allocating the memory, pins it (`virgl_renderer_resource_pin`, patch 0041: `glBufferData(GL_EXTERNAL_VIRTUAL_MEMORY_BUFFER_AMD)`,
which Zink imports as a Vulkan host pointer, the same mechanism the Venus host-visible blobs use on RADV). One copy instead of
three (guest bytes, GL mapping, shadow), nothing compared at submit or fence, a blob is zeroed before the GPU first sees it, and
`VIRGL_CAP_ARB_BUFFER_STORAGE` is advertised only when the host has `GL_AMD_pinned_memory`. Destroy order: vrend unref first
(it `glFinish()`es a pinned buffer, so the GPU is idle of that memory), then the memory is freed. Host measurement
(`conformance/tools/persistent.c`, per frame, 4/32/128 MB of live persistent buffers): the old scan 0.46/1.44/3.67 ms, pinned
0.26/0.20/0.20 ms. The SHM fallback on the PS5 is still pinned (the flexible budget charge is one span).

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
total HOST3D blob limits. Transfers remain bounded to 64 MiB per wire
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
keeps about 4 GiB of direct memory free when the PS5 launcher donates 8 GiB
to the guest; each refusal logs the SDK phase/result and measured largest
run, not just the logical quota.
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

The native `0x109` handler replies with a positive `EPROTO` rather than
disconnecting on a malformed status query; reply send failures log the
header/body phase and socket errno. A socket whose peer already closed cannot
be kept alive. Core 13l waits up to 120 seconds while a gpud connection is
live; it no longer mistakes a long Zink submit for a dead peer.

Virgl capsets 1 and 2 are generated and validated once immediately after
renderer initialization, before any guest GL context exists. Subsequent
`GET_CAPSET` replies use immutable cached bytes; there is no per-client GL
work or allocation. This matters because pinned vrend 1.2.0 queries MSAA
support by temporarily binding an FBO and then incorrectly binding FBO zero:
regenerating capset 2 while another client's draw context is current would
invalidate its next `CLEAR`/draw. Cache failure keeps virgl fail-closed; the
cached storage is released only after all client workers drain at shutdown.

Each gpud client has its own native worker. EGL's current context is
thread-local, so a fresh worker cannot use `eglGetCurrentContext()` as the
share group for a new virgl guest context: that would silently create a
separate Zink/RADV device. Vrend anchors every new shared guest context to
the lifetime-owned ctx0 EGL context when the worker has no current context.
Native gpud disables Mesa glthread (context unbind otherwise drains a queued
GL worker), and the PS5 RADV/Zink build enables its persistent disk shader
cache through the private, writable `/data/ps5wl/cache` directory; if that
directory is unavailable, disk caching is disabled without changing guest
settings. Guest GL fence waits use shared GLsync in vrend's sleeping sync
thread; ctx0 retains EGL native-fd fences for Venus. The Venus ring and
monitor start transactionally before publication, log failed thread starts
with requested 512 KiB stack and errno, and never join an unstarted worker.
Native per-client gpud workers reserve bounded 2 MiB stacks. Per-fence vtest
traces require an explicit verbose diagnostic build; status errors, context
failures, slow (>1 s) requests and 15-second summaries remain visible.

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
The gpud holds one SHM (or direct-pool) mapping that is also the pinned storage of the GL buffer (256 MiB per blob, 1 GiB total,
matching the core's 256 MiB resource cap); a refusal logs size, context, live blob charge and the failed stage. The memory is
zeroed before the GL buffer is pinned to it. There is no merge: guest writes and GPU writes hit the same bytes (see the pinned
persistent buffers paragraph above). The guest never maps a fake dma-buf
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

The native GLsync worker waits on GPU fences and wakes gpud over a nonblocking
pipe. Ready guest timelines with no blocked prefix can publish without the
renderer registry. A query-bearing fence records its query watermark and
wakes only that context's owner; result bytes are published before its fence.
Ctx0 export fences retain their EGL path. The socket poller's sleeping retry
is 20 ms while fences remain outstanding. `sync-wait-return` and `fence-retire`
records identify the GPU signal-to-guest-notification latency.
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

## PS5 in-place virgl backing (no staging)

The PS5 GPU server borrows donated guest frames directly with the core's
`LKL_CTL_RAMMAP` and attaches the resulting iovs to vrend. The native FreeBSD
VM keeps its separate socket/staging protocol; PS5 does not compile the
`RESOURCE_ATTACH_BACKING` or `STAGING_PUSH/PULL/RELEASE` handlers and answers
legacy copy-based commands `EOPNOTSUPP`. No anonymous, direct, or Venus-pool
staging allocation is a PS5 fallback.

The BOOT-time preflight waits for the core's guest-RAM frame table (RAMMAP
QUERY returns `ENXIO` until BOOT reserves it), then probes two scattered 4 KiB pages
(guest frame 0 and the last frame) with read-only and read-write aliases in the gpud process, unmaps both,
and arms the HALT quiesce barrier. `GET_PARAM(0x10A1)` returns valid=1 only
after this succeeds. The core gates its first virgl GPU probe on that
capability, with a bounded BOOT refusal rather than silently booting software
GL if it is unavailable. The compositor's BOOT recipe and preflight use the
same accepted donation and guest-RAM length.

Each `RESOURCE_ATTACH_RUNS(0x10A)` chunk carries the global resource ID,
total run count, start index, count (at most 128) and 64-bit guest-frame
offset/32-bit byte length per run. The final chunk maps all runs via bounded
4 KiB-exact mappings in 1 GiB windows of a reserved arena (the core owns each window's page tables, see
lkl-freebsd `docs/PS5_OWNED_PAGE_TABLES.md`) and attaches them to
vrend as borrowed iovs. A run costs exactly the 4 KiB pages it touches. The library caps live mappings at
1 GiB of real bytes / 32,000 calls and validates every guest offset against the
BOOT length; refusals return a positive errno for that resource only.
Failed UNMAP keeps the guest pages pinned and a token for retry; peer EOF
cannot recycle them. HALT requests quiescence off the Wayland main thread:
stop accepting attaches, detach/reap every borrowed window, then notify
the core `QUIESCE_DONE` only when the live map count is zero. A refused HALT
does not RAM_RETURN, DETACH or exit while a gpud thread may still touch a
guest mapping; it retries without a spinning loop.
`RAMMAP QUERY` describes the published table and live exports, even after
Linux enters DEAD. An `ENXIO` response alone is not proof that exports were
revoked: gpud may forget local tokens and reset the adapter budget without
UNMAP only after the core accepts `QUIESCE_DONE` for its pmap.

The Venus server's thread-worker join uses a 30-second *idle* deadline, reset
whenever a context finishes. Exceeding the shared five-second drain budget is
not a sticky device wedge. A stop only succeeds after the vtest clients,
scanout reaper (including dumb windows), virgl cleanup, render clients, Venus
context workers and outstanding fences are gone. If any stage remains unsafe,
the compositor keeps the donor process and memory alive and retries; it must
not call native process exit on a drain refusal. An external force-kill of that
parked owner remains unsafe until the core process-exit quiesce bypass is fixed.

HOST3D blobs and Venus shareable images are distinct resources and still
retain their own import ownership until their producer/consumer
lifetime contract is implemented; the in-place change removes only virgl's
guest-backed staging duplication. Native host coverage includes an actual
fake-core memfd mapping and failed-UNMAP retention in
`compositor/tests/session-rammap-adapter.c`, plus the BOOT-before-first-virgl
gate in the PS5 session host fixture.

## Zero-copy 2D (dumb) scanout export

`GET_PARAM(0x10A4)` answers `[1, 2]` (3D images and dumb windows) once the
compositor bound `ps5wl_gpud_dumb_enable` (session: `session_ps5_dumb.c`, after
RAM donation, before BOOT); otherwise `[1, 1]` and 2D shows no output, never a
copy. The core exports a dumb BO's guest-RAM runs: `SCANOUT_DUMB_BEGIN
[width, height, stride, virtio format, total runs] -> [errno, handle lo, hi]`,
then `SCANOUT_DUMB_RUNS [handle lo, hi, START, n] + runs` (note: START only; the
total was fixed by BEGIN), the completing chunk answering `[errno, 25, handle,
23-word descriptor]`; `SCANOUT_RELEASE` as for 3D. Decoding and the run rules
(16 KiB-group offsets, all but the last length whole groups, inside RAM, enough
bytes for the last row) live in `vtest/ps5_dumb_scanout_wire.h`.

The window is NOT a RAMMAP window. RAMMAP windows are raw PTEs with no vm object;
Sony's GPU grant (`sceKernelMprotect` CPU+GPU, what RADV's host-pointer import
does) refuses them (g41, g42 path A: rc 0x8002000d, import -1000072003). The
guest RAM is direct memory this process donated, so the compositor maps the
same physical runs as ordinary SDK views (`sceKernelMapDirectMemory`, prot 0x33,
FIXED, back to back in a reservation; frame offset = byte offset into the
concatenation of the donated extents in donation order). Console proof (g42
path B): three non-adjacent runs, write-back 4 KiB PTEs (LKL_RAM_PROBE),
mprotect rc 0, RADV LINEAR import at the guest stride (7680 = rowPitch), GPU
read and write of all 2,073,600 pixels, 0 mismatches. The descriptor
(`ps5wl_dumb_desc_fill`) carries the window VA/bytes, LINEAR tiling, the stride
and image-flags bit 1; the compositor accepts it only if the live gpud ticket
names exactly that window (`ps5wl_gpud_scanout_window`), samples it through
wlroots patch 0010's LINEAR host-image path (row pitch must equal the guest
stride, else refusal, never repacked), and the window is unmapped only after
both the core's RELEASE and the compositor's ticket are gone (a failed unmap
retains the window and fails the gpud stop with EBUSY so RAM is never returned
under a live view). Native tests: `tests/vtest-dumb-scanout.py` (real gpud
code, in-process ticket probe), `tests/ps5-dumb-scanout-wire.c`,
`compositor/tests/session-dumb-adapter.c` (fake SDK, extent-crossing runs),
`compositor/tests/zc-import-host.c` (LINEAR import and redraw on lavapipe).

## GPUD stop and guest donor ownership

The shared five-second GPUD drain budget is not a device-wedge verdict.
`render_stop_wait` extends its 30-second idle deadline when a stock render
context worker actually returns from Vulkan/fence cleanup (pinned renderer
patch `0121-render-worker-finalization-progress.patch`), and only a joined
render-server thread proves all of its workers have stopped. Success also
requires joined vtest/virgl cleanup, no pending dumb scanout windows, and zero
remaining GPUD contexts and fences. On any refused drain, the compositor
retries and stays alive with the donor owned; it must not HALT, return that
RAM or exit. An external SIGKILL bypasses this protection: operators must
not force-kill a compositor parked in drain until the core exit hook is fixed.

## Refused backing and the poisoned guest context (G5 prep)

`tests/vtest-attach-refusal.py` and `tests/vtest-attach-budget.py` (real gpud,
real RAMMAP library, fake core with injectable MAP refusals, real vrend) pin
down what a refused `ATTACH_RUNS` does:

- gpud and the library keep the refusal inside one resource: positive ENOMEM,
  nothing stays mapped (a resource whose second RAMMAP call is refused gives
  back the first call's windows), the connection and every other resource keep
  working, the same resource attaches on retry, 600 refused 2000-run attaches
  leak no partial-run metadata, and UNREF leaves no window.
- Superposition's 66,355,200-byte / 36-run resource and ~2364 scattered
  entries attach in place; filling the library budget (13 x 64 MiB here)
  ends in a clean ENOMEM for the next resource and releasing resources makes
  room again.
- **Hazard (virglrenderer 1.2.0, not gpud):** vrend latches `ctx->in_error`
  on the first context error and never clears it (`vrend_renderer.c`
  `vrend_report_context_error_internal`, `vrend_hw_switch_context_with_sub`
  refuses an errored context). A stream that references a resource whose
  backing was refused therefore kills that guest context for the rest of the
  session (test: next valid stream on it fails; other contexts and new
  connections are fine). gpud cannot repair it. The poison cascade of the old
  Superposition runs (R1001/R1008) is this: a refused backing makes the core
  drop a whole SUBMIT_3D stream, the dropped stream's CREATE_OBJECTs never
  exist, and later commands reference missing handles. The test also shows the
  remedy is feasible: the same stream with only the offending command skipped
  (a same-length NOP) is accepted by vrend, the valid commands run and the
  context stays healthy. That skip belongs in the core's stream walk
  (`virgl_submit_run`: forward the commands around the unbacked transfer
  instead of failing the stream).

## ps5_zc_scanout: several live images, and when failed(35) happens

The core caches up to 4 exported scanout images across SET_SCANOUT rebinds, so
the compositor global keeps several `ps5_zc_image` objects live (at most
`PS5_ZC_MAX_IMAGES` = 8 imported at once: the core's cache, the 2D window and
an eviction overlap) and the core presents on any of them. Rules
(`compositor/src/backend/ps5/zc_scanout.c`, tested by
`compositor/tests/zc-scanout-host.py` with a real wayland client, real
wlroots scene and renderer, lavapipe as host driver only):

- presenting image B never fails image A: A's scene node is hidden, A stays
  presentable; no re-import happens on a flip between cached images;
- one frame in flight per image: a second present before `done` is
  `failed(EBUSY)` for that image only; a pending frame superseded by another
  image's present is completed by the commit that shows the next one;
- destroying an image with a present pending drops it silently (no `done`,
  no `failed`); every acquired gpud ticket is released;
- `failed(35)` (EAGAIN) is returned in exactly one case: `create_image` while
  8 images are already imported, raised before any acquire or mapping, so a
  retry with the same handle works as soon as an older image was destroyed. It
  is transient by construction. Every other refusal (EACCES forged descriptor,
  ENOENT unknown handle, EINVAL shape/stride, ENOMEM/EIO mapping, ENODEV
  output gone, EBUSY) is terminal;
- the other source of 35 in g43/g44 was gpud's scanout registry `trylock`
  (EAGAIN while gpud registered/reaped another image). `acquire` now takes the
  lock (holders keep it for a few instructions and never wait on the
  compositor).

## Capacity: live resources per connection and RAMMAP call slots (g44 Superposition)

g44's Superposition died on two caps that both sit at ~4000: the RAMMAP
library's live-call cap (`PS5WL_RAMMAP_MAX_LIVE_MAPS` 4000 = the core's 4096
slots, one per attached resource whatever its size: first refusal at resource
id 7157, 309 MB live) and gpud's `LIMIT` of 4096, which also bounded the live
resources of one connection. gpud now has a separate `RESOURCE_LIMIT` (65536;
a resource is a hash entry plus a struct, no array is sized by it).
`tests/vtest-attach-scale.py` (12,000 and 30,000 concurrent small scattered
resources of 1-5 groups, data checked, three half-churn waves, nothing left
mapped, attach cost flat: 30k = 2.2/1.9/2.2/2.3 s per 7.5k attaches) passes on
the host. Capacity change (core hwgl13y: 32768 RAMMAP slots, GPU_RES_MAX 32768):
`PS5WL_RAMMAP_MAX_LIVE_MAPS` 4000 -> 32000 in `ps5/app/ps5wl_rammap.h`, and the
arena first-fit search starts at a lowest-free hint and skips fully-busy
bytes (same answer as a scan from granule 0, proven against a plain scan over
random attach/release/block sequences by `compositor/tests/rammap-arena-first-fit.c`;
a mutant that never lowers the hint fails it). `vtest-attach-budget.py` pins the
cap (refusal at exactly 32000 live calls); the fake core has 65536 slots
(`compositor/tests/rammap-fake-core.h`, `-DFAKE_MAPPINGS=n`); the console core's
table is the limit that must match the constant.

## R4s4 backing refusal and memory accounting

On PS5, ATTACH_RUNS uses bounded metadata until its final chunk. A refusal
with a failed rollback keeps the still-live windows charged to that exact
resource and returns `4095`, so the core waits for `DETACH_BACKING` proof
before returning the guest's request. A partial dumb-scanout rollback also
returns the retained window token to its alias reaper. Neither path can
grant reuse just because the operation returned an error. Native FreeBSD
staging retains its own per-resource allocation behavior; PS5 has no staging
allocation to retry.

The request shape is `[id, TOTAL, START, n]` + n runs (decoded once in
`vtest/ps5_attach_runs_wire.h`; gpud read START/TOTAL swapped in g37 and
refused every resource silently). Native test of the whole path, with the
console's `vtest.c` (`-Dinplace_test=true` compiles the in-place code on the
host), the real compositor RAMMAP adapter and library over a fake core
(`compositor/tests/rammap-fake-core.h`, raw-PTE model with reservations) and a
real vrend: `meson setup build/gpud/host-virgl-inplace gpu-server -Dvkr_source=…
-Dvirgl_gl=true -Dinplace_test=true -Dinplace_app=build/ps5/session-inputs`,
then `python3 gpu-server/tests/vtest-attach-runs.py
build/gpud/host-virgl-inplace/gpud-host-inplace`. It lends guest-RAM-file
windows to vrend (1 run, 3 chunked scattered runs, GL texture + staging buffer
for COPY_TRANSFER3D) and checks vrend's TO_HOST reads and FROM_HOST writes hit
the guest file through the borrowed iovs, the g37 swapped words and other
refusals are resource-scoped, and UNREF unmaps every window.

### Matching VirGL retirement proof

Core and gpud ship together. VirGL boots only after `GET_PARAM(0x10A5)`
returns `[1, 2]` (2: snapshot proofs). The private `RESOURCE_RETIRE(0x110)` command identifies
the operation (importer detach, backing detach, final owner release,
context close or dumb alias release), resource ID and transaction nonce.
The reply echoes that identity and reports `DONE`, `PENDING` or `REFUSED`.

Two proof workers share one request record per connection. A worker takes the
connection owner before checking its native fence, attached and retained
bindings, compositor sample/reaper references and mapping token. It does not
hold the registry across an admitted owner marker, helper destruction or a
negotiated provider UNMAP. A foreign marker first obtains the producer's
stream lease without waiting under either lock. Legacy release without
ownership proof still uses the guarded path. `PENDING` releases
the core's wire slot, not its ID. EOF is not a release certificate. Unresolved
work or failed UNMAP prevents reuse; HALT can reap quarantined mappings only
with a separate release proof.

Snapshot proofs: a proof is DONE when every native span (submit, transfer) its
stream had started when the request arrived has retired on the GPU, and not
before; spans that start after the request are not waited for
(`virgl_native_ready_snap`, `virgl_work_seq`). The request arrives in stream
order, so every earlier span has already run. One marker fence covers every
proof whose snapshot it postdates. A stream that keeps submitting therefore
cannot postpone its own detach/unref proof for ever (the earlier proof chased
the newest work: `tests/vtest-snapshot-proof.py` shows 267,000 later submits
without a DONE on the old code), and the core need not hold the context's
later commands while a proof is pending. Guest pages are still returned only
after the proof, which also needs every importer's reference dropped.
`tests/snapshot-proof-mutants.py` must fail for a proof that skips the wait, a
snapshot that forgets earlier work, an owner release that ignores an importer,
a proof that chases the newest work, and a marker that covers nothing.

`tests/vtest-retirement-proof.py` tests this with real vrend, native mapped
windows, a compositor ticket, an unfenced producer EOF and injected scoped
MAP/UNMAP rollback failures.

The PS5 GPU-test compositor can opt in to `-Dalloc_site_profile=true`
(default off). Its existing 15 s diagnostics worker reports the ten fastest
growing live requested-byte buckets, grouped by malloc/calloc/realloc and
anonymous mmap caller/parent PCs, with module offsets where `dladdr` resolves
them. Fixed-capacity, trylock tables report missed updates instead of holding
the main loop. Linker `--wrap` covers executable and static-archive references,
**not** allocations internal to Gallium/RADV DSOs or libc; cross-DSO frees can
leave stale tracked pointers. The own-pid VMMAP sample also logs top-three
growing start/end ranges, so unexplained anonymous growth remains visible.

At virgl context destruction gpud reports the remaining borrowed guest-RAM
window bytes and blob SHM/direct bytes separately. At Venus context
destruction its host allocation charge, owned/imported mapped SHM views and
process-lifetime high-water marks are logged; imported views can alias an
owned object and must not be added to physical consumption. These counters
do not measure unrelated compositor allocations.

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

## R4s4Q2 native GPU allocation admission

P's 2,560 MiB **RSS high-water** governor was unsafe: the PS5 charges the
8 GiB donated guest RAM mapping to the compositor process, so even a
16 KiB Zink allocation was refused during guest boot. An earlier glmark2
run scored 275 but native GPU allocations were refused and the renderer
reported an incomplete framebuffer; that score does not constitute a pass.
Q records RSS only for diagnostics, never as an admission input.

Before gpud starts, configure a process-wide, PS5-native governor. The
diagnostics worker takes a structurally checked own-PID VMMAP baseline before
guest BOOT, then refreshes it every 15 s. Native anonymous/SHM *virtual*
growth above that baseline is capped at 409 MiB; tracked SHM and anonymous
backings also count between samples. Missing or stale samples fail new
flexible allocations closed without blocking the compositor loop. Separately,
after RAM donation, the largest actually free PS5 direct-memory extent sets
the physical direct budget. Q/13n's 1,408 MiB fixed floor was too high:
Superposition received repeated `GL_OUT_OF_MEMORY` when RADV BO allocations
were refused at 2,156,642,304 B tracked direct-live, although the adjacent
SDK query still reported a 1,971,978,240 B largest-free physical run; the
renderer later SIGSEGV'd. Q/13n is withdrawn. Q2 keeps a 512 MiB
**largest-free-run** system floor, reviewed by Ps5Mem (the core draws no
post-donation direct memory; VideoOut's flip buffers were allocated before
donation). The diagnostics worker refreshes capacity every 15 s from the
SDK's actual largest-free query, subtracting tracked direct allocations
racing that query. If the query fails or free falls below the floor, new
direct allocations fail closed until a successful sample; the previous cap
must never remain usable. The 8 GiB donor's initially measured 2,560 MiB
largest extent leaves at most 2,048 MiB GPU growth before the next sample;
at Q's first refusal, the measured free run left ~1,460 MiB above the
reviewed floor. No Sony service demand after BOOT has been measured, so
the 512 MiB safety margin is conservative rather than a proved maximum.
Both limits are native build settings, not guest environment variables,
distro settings or package pins.

RADV BOs and preallocated Venus/virgl pools reserve their physical pages
once; Venus slices suballocated from a reserved pool do not charge them a
second time. Anonymous virgl backing and Venus SHM reserve the flexible
growth window before mapping and release it on destruction. Each refusal
names its class, request size, tracked live bytes, sample age, measured
remaining direct extent, and the current RADV BO VRAM/GTT split where
available. Repeated refusals are logged at power-of-two counts rather than
one line per failed allocation. `tests/ps5-gpu-budget.c` exercises Q's actual
2,560 MiB post-donation extent, 221,069,312 B GravityMark request, the
1,971,978,240 B free extent at the first Superposition refusal, a 128 MiB
allocation racing the SDK query, fail-closed query failure, sample staleness,
and 40 concurrent flexible allocations; the host BOOT fixture covers the
post-donation wiring. O's burst mapping class remains unobserved, so its
specific prevention on the PS5 is not yet proven. A refusal remains an
allocation failure, not permission to poison a Venus context or close a
virgl connection.

Q2/13q reached the PS5, and its direct-free sampler kept the physical
limit above the measured live GPU allocations; there were no direct-budget
refusals at the first failure. A user-launched Superposition instance instead
hit `vrend_decode_create_surface_common: context 21 Illegal resource 2570`
after that resource was backed through the anchor vrend context 2. Four
`SUBMIT_CMD2` EINVAL statuses caused the core to quarantine its guest context
15, followed by guest `0x1205` submit errors. The 4 KiB flexible-budget
refusals at the same time had successfully used the direct staging fallback.
This is **not** a Q2 benchmark pass or evidence that the 512 MiB floor caused
the renderer fault. Core-side attach-before-submit ordering on the first
13q async-status run is under investigation; Q/13n did not log an illegal
resource, but failed independently on its older direct ceiling.

The PS5 Mesa disk cache uses private `/data/ps5wl/cache` as Mesa's database type with one part capped at 64 MiB (a single index and data file; no start-up probe write). Sony's `posix_fallocate`
returns `ENOSYS` for its index; `0012-ps5-cache-index-fallocate.patch` retries
with `ftruncate` before `MAP_SHARED`, rather than silently leaving the index
empty. The cache's existing opt-in destruction summary reports hits/misses
for repeated GL workloads. This is a native driver cache only; stock guest
Mesa, its packages and configuration are not altered.

## Venus LINEAR PRIME presentation

Virtual dma-buf and LINEAR modifier export are enabled when gpud has VirGL,
the required PS5 shared-map symbols resolve, and the native Vulkan device can export opaque
SHM with a compatible one-plane layout. The guest exports the resulting
virtio-gpu GEM object as a Linux dma-buf. Pass that descriptor to Xwayland
DRI3 on the same guest device; this does not advertise Vulkan dma-buf
import or cross-device sharing. If Xwayland offers no usable image
modifier, stock Mesa may use a dedicated PRIME transfer buffer, with the
same SHM backing. Either route removes X11 full-frame socket uploads;
VirGL still uploads from the existing SHM mapping to its native texture.

Which formats carry the LINEAR modifier. `vkGetPhysicalDeviceFormatProperties2`
answers one entry, LINEAR with the native driver's own linear-tiling features,
for every single-plane colour format the native device can make a linear image
of (`vkr_linear_format()`, `vkr_linear_modifier_lists()` in `vkr_linear.h`);
depth/stencil, block-compressed and multi-planar formats and formats without
linear tiling answer none. Until 2026-12-19 the list was the four 8-bit
R8G8B8A8/B8G8R8A8 formats and every other format reported no modifier at all.
Mesa's Wayland WSI offers every format the compositor offers (KWin: A2R10G10B10
first) without looking at the driver's list, and `wsi_configure_native_image`
turns an empty modifier list into `VK_ERROR_OUT_OF_HOST_MEMORY`: vkcube, which
takes the first format, got a NULL swapchain and crashed in
`vkGetSwapchainImagesKHR` (Bazzite guest, Mesa 26.3.2: formats 58, 64, 97, 91
and 4 failed, 37/43/44/50 worked). `tests/venus-linear-modifiers.c` queries
those five formats (the count query and the array) and checks that the four
8-bit answers are unchanged.

The compositor side, measured on the console (pf251, vkcube on Wayland): the
opaque linear alias (0123) imported the four 8-bit formats only, so the default
A2R10G10B10 swapchain (KWin imports it as virgl format 233, B10G10R10X2) had
every set-type refused with errno 45 and the window stayed black; and an
alias was refused whenever the image's slice (pitch * height) was not a
multiple of the 4 KiB allocation granule (641x483: 1360128 in 1363968;
300x200: 256000 in 258048), so only some window sizes worked (500x500 and
1280x720, whose slices are multiples, did). Patch 0175 (`vkr_linear_alias.h`,
`tests/venus-linear-alias.c`) imports B10G10R10A2/X2 and R10G10B10A2/X2 too
and accepts an allocation up to 64 KiB larger than the slice. GL has no
internal format for A2R10G10B10: `GL_RGB10_A2` is Zink's A2B10G10R10, so the
alias takes whichever of the two Zink reports, and when it is the
red/blue-exchanged one the sampler view exchanges red and blue
(`venus_swap_rb`). Every refusal is now logged on stderr with the guest's
format code, size and the numbers compared (`venus linear alias refused: ...`;
the first 32 and every 1024th). The 16-bit and 64-bit formats (565, 16-bit
UNORM and FLOAT: 4, 91, 97) still have a swapchain image but KWin's import of it
is refused by that same log line; they are not imported.

The console admits at most 320 MiB of live export mappings and preserves a
64 MiB flexible-memory floor, charging in 2 MiB units. The charge follows
the mapping until the last producer or consumer reference releases it.
`gpud venus linear shared_live=… pending=… refused=…` reports total charged
bytes, in-flight allocation bytes (included in `shared_live`), and
cumulative refusals. Compare with `flexible_available` in the periodic
`gpud venus backing` line. A native PS5 run measured one 8 MiB charge per
1080p image and one 31 MiB charge per 4K image, with zero extra flexible
charge for the second Vulkan import and CPU borrower. Admission rounds the
4K charge to 32 MiB. Resize can keep old and new swapchains alive
concurrently. If admission fails, the allocation returns out-of-device-memory;
stock Mesa does not retry that swapchain with software presentation.
Venus submits the native allocation asynchronously. When the blob ioctl
returns an allocation failure, the renderer retains only the refused ID
until the guest's `vkFreeMemory`; no native allocation or charge remains.

The guest test `gpu-server/tests/venus-dri3-xcb.c` checks the stock WSI's
unbound 4 KiB sync-file probe, LINEAR export, Xwayland pixmap and Present
round trips, a deliberately delayed producer, and the lifetime of two
overlapping four-image chains. Run at both 1920×1080 and 3840×2160.
The isolated FreeBSD Lavapipe test imports raw SHM using
`VK_EXT_external_memory_host`: stock llvmpipe opaque FDs contain a private
header at byte zero, whereas the PS5 RADV payload starts at byte zero.
This adapter is not compiled into the PS5 renderer.

## PS5 guest-rendered scanout image export

Private vtest GET_PARAM `0x10A4` (value 1 = 3D images; 2D dumb scanouts stay
fail-closed) is answered on any connection, with or without a virgl context
(the core's BOOT gate and anchor probe ask before one exists), once vrend is
initialized, the Venus direct pool is registered and Mesa exports
`ps5wl_mesa_scanout_release`.

Which images become aliasable is decided at birth. `virgl_create_global` sets
`ps5wl_scanout_wanted()` (an executable-exported symbol Zink resolves by
dlsym, like the pool's `ps5wl_venus_alloc/free/ready`) while it creates a
guest resource explicitly bound for scanout, or an exportable-format shared
2D render target with one level, layer and sample. The latter can become a
KMS framebuffer without carrying `VIRGL_BIND_SCANOUT`. Zink gives the
image a dedicated direct-memory allocation, `VK_IMAGE_CREATE_ALIAS_BIT`,
sampled usage and the RADV scanout hint (no DCC),
and forces `general_layout` so the image only ever holds
UNDEFINED/GENERAL. Every other image is an ordinary Zink image and takes
nothing from the pool. vrend stores guest B8G8R8A8/B8G8R8X8 in `GL_RGBA8`, so
the Zink image is `VK_FORMAT_R8G8B8A8_UNORM` (B8G8R8A8 is also accepted); the
compositor samples it as the opaque XBGR8888/XRGB8888 view.

`0x10B [global resource id]` resolves the virgl resource's *existing* GL
texture through Mesa GL interop (never a fresh image, transfer or staging
buffer) and answers `[status, 25, handle lo, handle hi, 23 descriptor words]`.
Export refuses images that were not created with the pool slice, non-2D,
mipped/layered/multisampled, non-optimal, non-sampled images; a failure answers
`[positive errno, 0]` and there is no alternate PS5 presentation path.
`0x10C [handle lo, hi]` drops the core reference; socket loss drops its
outstanding references.

An untrusted Wayland physical address is never accepted as authority:
`ps5wl_gpud_scanout_acquire(handle, desc, 23, &ticket)` checks every descriptor
word against the live gpud export under a trylocked registry, then adds an
independent compositor reference. The compositor must acquire before mapping
the direct range and release after destroying its imported VkImage and
unmapping the range. GL/Vulkan destruction and direct-slice reuse occur only
on gpud's reaper thread after **both** references leave; drain waits for it,
otherwise returns `-EBUSY`. Writer GPU completion and compositor flip
completion are separate core/presenter fence obligations, not implied by
export.

Native proof of this exact path is `compositor/tests/zink-export-oracle.c`
(`ps5wl-zink-export`, E2): a real vrend CLEAR stream into a SCANOUT-bound and a
plain resource, export refusal for the plain one, descriptor authentication,
a separate VkDevice importing the compositor's mapping and reading the
GPU-written pixels in place (and a second frame through the same import),
release ordering and pool return.

Zink creates a GL texture's VkImage *lazily* (first use), long after
`glTexStorage2D` returns, so the creation-time hint alone never reaches it.
`virgl_scanout_prepare` therefore runs inside the hint window of
`virgl_create_global` for those candidates: Mesa's GL interop lookup
finalizes the texture (the image is born on a pool slice) and the returned
ticket is dropped at once. This was reproduced and fixed natively with
`gpu-server/tests/zink-scanout-export-host.c`: the pinned, patched Mesa built
for the host (Zink over lavapipe, `-DPS5WL_PS5_SCANOUT -DPS5WL_PS5_ZINK_NO_DRM`,
a minimal Vulkan loader shim, a fake direct pool) driven like vrend drives it.
The native oracle also checks the unhinted shared render target through two
frames and verifies refusal of an otherwise identical private render target.
The host Mesa test asserts that only the hinted image takes a pool slice, that a plain texture
is refused with a reason, that the hinted one exports (R8G8B8A8_UNORM, optimal,
ALIAS|MUTABLE|EXTENDED_USAGE, sampled), that the slice stays pinned by the
Mesa ticket after the GL texture is deleted and returns when the ticket and
context are gone. Refusals carry their reason words to gpud's log.

## Conformance status through gpud (VK-GL-CTS 1.4.7.1, piglit; host Zink over lavapipe, in-place route)

`conformance/run.py` / `piglit_run.py` (`--inplace` = the console's route: `gpud-host-inplace`, ATTACH_RUNS backing, TRANSFER3D). A case
that passes directly but not through gpud is "ours". GLES2 17,165: 0 ours. GLES3 44,778 and GLES31 37,802: what remains is host-renderer
behaviour, reproduced without gpud or not applicable to the console GPU:
- transform feedback (about 360 GLES3 cases, triangles only): one pixel differs between a TF-captured draw and a plain draw of the same
  extreme-valued triangles. `conformance/tools/tfreplay.c` replays the dumped dEQP iteration as plain GLES3 and fails identically on
  direct Zink + lavapipe (variant: all draws captured), passes when every draw is paused. Lavapipe's draw path with streamout.
- GLES31 `sample_variables.sample_mask_in` multisample_rbo_1/2: lavapipe has only 1 and 4 samples, so a 1- or 2-sample renderbuffer is
  allocated with 4 while the virgl guest believes 2 (direct reports 4 to the test, virgl reports 2). RADV has 2/4/8.
Fixed here: 0037 (3D/array upload strides), 0038/0039 (`GL_EXT_texture_shadow_lod` is not needed for compare operands: 148 GLES31
cases), 0040 (1D-array sub-uploads), 0042 (a tessellation control shader reading `gl_out[other invocation].gl_Position` after
`barrier()` lost the read: the whole `tessellation` group, 437 cases, now passes), 0052 (legacy `GL_CLAMP` on the core-profile host: with a
linear filter the shader saturates the coordinate (after the divide for projective lookups, in texels for RECT) and the sampler clamps to
border; with nearest filtering it is clamp-to-edge: all 102 `texwrap` piglit cases pass).
0043/0045/0046 (read-back honours the guest's layer stride, counts compressed layers in block rows, goes through `glGetTexImage` for
multi-layer reads because `glReadPixels` reads one layer; the host blitter draws every destination layer of one blit: s3tc array /
cube-array `getteximage` and `generatemipmap`), 0044 (a depth-only or stencil-only view of one combined depth-stencil texture gets its own
texture object: `GL_DEPTH_STENCIL_TEXTURE_MODE` is a texture parameter and `glCopyPixels`/`glDrawPixels` of depth+stencil sample both in one
draw), 0047 (an alpha-only buffer's constant blend factor is `CONSTANT_ALPHA`, not a swizzled shared blend colour), 0048 (exact Z24 <-> host
32-bit depth conversion: a cleared 1.0 came back as 0xffff00ff), 0049 (alpha-only integer buffers and every MRT slot keep alpha in R),
0050 (point-sprite replacement also applies to polygons drawn with `glPolygonMode(POINT)`), 0051 (a dual-source output next to
`gl_FragColor` stays a second output of draw buffer 0 instead of becoming draw buffer 1).
0073 fixes compressed 2D-array/3D sub-uploads: vrend already repacked all layers, but passed only one layer's byte count to
`glCompressedTexSubImage3D`. The multi-layer case is covered by `conformance/tools/s3tcarray.c` alongside its single-layer test.
Venus (`dEQP-VK`, copy route, 16,200 sampled cases over 18 groups beyond api/memory): 0 ours-only except the sparse family. Sparse
images (`sparse_resources.shader_intrinsics`, `image_rebind`, `image_sparse_memory_aliasing`, `glsl.texture_functions.*sparse_*`, about 15% of
the sparse group) fail only with lavapipe as the host: every host-visible allocation is a host-pointer import (the pool / SHM design) and
lavapipe commits sparse pages by mapping the allocation's fd, which a host-pointer allocation does not have, so residency reads as
non-resident (`llvmpipe_resource_bind_sparse` does `mmap(.., mem->fd, ..)`; a host-pointer allocation has fd -1). `sparse_binding`,
`sparse_residency`, `buffer`, `block_shapes` pass.
The console's RADV has the same shape of problem with a different mechanism: its PS5 winsys implements a sparse bind as
`sceKernelMapDirectMemory(at, size, physical + offset)` (`radv_ps5_vrange_bind`), which needs the bound buffer's direct-memory address, and a
host-pointer import (`radv_ps5_buffer_from_ptr`, every Venus host-visible allocation) was created with `physical = -1`, so the bind fails
("radv/ps5: sparse bind ... failed"). RADV has no fd import either. Fix: `ps5wl_venus_physical_of()` (the pool knows each chunk's address and
physical base) and Mesa patch 0016, which makes `from_ptr` ask for it (dlsym, like the budget and scanout hooks) and record it. Memory that
is not pool memory (the SHM fallback) stays unbindable. Not yet exercised on the console.

## Process allocator layer (default off; `-Dprocess_alloc=true`)

Motive (R24, 2625.8 s): a gpud worker held `virgl_lock` for 3.1 s blocked in a kernel wait inside the SDK allocator (jemalloc in
libSceLibcInternal), called from libgallium (`_mesa_glsl_parse -> ralloc_size -> malloc`); the holder of the allocator lock is unknown.
The layer makes the EXECUTABLE's malloc family independent of that allocator on hot paths. The Mesa DSOs join it only when they are the
`deps/mesa/build.sh ps5 --process-alloc` set (see "DSO side"); production Mesa stays on the SDK allocator.

### Design
- `gpu-server/alloc/ps5wl_alloc.{h,c}` over mimalloc 2.1.7 (pinned in `deps/versions.lock.json`; `deps/ps5/build.py mimalloc` builds
  mimalloc's single-source `static.c` into `build/ps5/sysroot/lib/libmimalloc.a` + `mimalloc.pc`; nothing else links it).
- ONE arena (`mi_reserve_os_memory_ex`, default 1 GiB virtual, `commit=false`: demand-committed) with `limit_os_alloc=1`,
  `arena_reserve=0` (no second arena), `purge_delay=-1` (no decommit/reset). A warmed process makes no mmap/munmap/madvise/mprotect
  for allocation. Only per-thread mimalloc metadata (one page) is still mmapped, at the first allocation of a new thread.
  Memory is never returned to the OS (RSS = high-water).
- Served from the arena: size <= 8 MiB and alignment <= 1 MiB. Larger requests and arena exhaustion go to `__real_*` (GNU ld
  `--wrap`, the `alloc_site.c` mechanism). `ps5wl_alloc_stats` counts those cold paths; the compositor logs them at start and at loop exit.
- free/realloc/usable_size route by ADDRESS (`p - arena_lo < arena_len`); a pointer outside is a libc pointer (`strdup`, libc
  internals, DSOs, over-limit blocks) and goes to the `__real_*` function. A realloc that outgrows the arena or limit moves the block
  to libc (data preserved); a libc block never moves back. `realloc(p,0)` frees and returns NULL (what this platform's libc does).
  `malloc(1..8)` is 8-byte aligned (mimalloc's smallest class; the SDK allocator's tiny class is too); everything larger is 16.
- Lazy init without malloc: state UNINIT/INITIALISING/READY/DISABLED with one CAS winner. While INITIALISING (another thread, or
  recursion from libc/mimalloc start-up) calls are served by libc, which stays correct because routing is by address. Init failure
  disables the layer (all libc).
- TLS: the SDK uses emulated TLS and the payload already contains the statically linked `__emutls_get_address` (weak, calls
  `malloc`). With `--wrap` that re-enters the allocator from inside a thread's first TLS access, so mimalloc is built with
  `MI_TLS_PTHREAD` (default heap in a pthread key; its only remaining TLS use is the message-printing guard, off). Reproduced on host
  (clang `-femulated-tls -static-libgcc`, no `MI_TLS_PTHREAD`): the test segfaults; with it, passes.
- Knobs: meson `process_alloc` / `process_alloc_arena_mib` (compositor), `PS5WL_PROCESS_ALLOC=true`,
  `PS5WL_PROCESS_ALLOC_ARENA_MIB`, launcher `make ps5wl-install-desktop.elf PROCESS_ALLOC=1 [PROCESS_ALLOC_ARENA_MIB=n]`. Combines with
  the census (`alloc_census`/`alloc_site_profile`): then the census wrappers (`alloc_site.c`) are the executable's only heap wrap and
  serve from the layer, and `malloc_usable_size` is wrapped to ask the layer. Enabled only in diagnostic installers (A6, A7). mimalloc hands the arena out in 32 MiB blocks and every
  allocating thread owns at least one: size the arena for (threads + live large blocks) * 32 MiB; overflow only falls back to libc.
- Census (with the census on): `census: process-alloc-mimalloc <label>: ...` repeats mimalloc's own `reserved`, `committed` (peak, total,
  freed, current: arena bytes made accessible), `touched`, `segments`, `arenas`, `mmaps` and `commits` (commit calls) lines every 15 s
  (`ps5wl_alloc_mi_stats`; `ps5wl-alloc-correct` checks the lines, a mutant that drops `committed` fails it).
- R57 (A6, 4 GiB arena at 0x1000000000): no heap growth (libc heap 62 MB), but two Venus `RESOURCE_CREATE_BLOB`s held the core lock
  15.5 s and 24 s with 2.8 ms CPU and the console stopped at ~387 s guest uptime with `flexible_estimate` 4.66 GB from the first sample
  (R45/R53 stopped near 1.8 GB, much later). A7 therefore sizes the arena to R53's live heap (1.39 GB): 1536 MiB.

### Host verification (`gpu-server/tests/ps5wl-alloc*.c`, meson option `mimalloc_source`)
`meson setup build/gpud/host-alloc gpu-server -Dvkr_source=<virgl src> -Dmimalloc_source=build/host/sources/mimalloc-2.1.7 --buildtype=release`
then `meson test`: `ps5wl-alloc-correct` (alignment, calloc, realloc grow/shrink/move, cross-thread free, blocks outliving their thread,
glibc-internal foreign pointers from strdup/realpath/getline, pre-main allocation), `-exhaust` (128 MiB arena overflows to libc and
recovers), `-stress`, `-stall` (the shim with its libc fallbacks behind a gate held 1.5 s: 8 workers ran 23 M ops with worst op 0.31 ms
and made zero libc calls; a 9 MiB request waited the whole stall). Mutations (always-in-arena, never-in-arena, lower-bound-only, free
ignoring range) all fail the correctness test. Stress, 8 mixed-size workers (24..8 MiB) + 1 thread looping 9-24 MiB malloc/free, 3 s per
implementation, WSL2 24 CPUs, gcc -O3, glibc 2.39, ns, includes an ~18 ns timer pair (3 runs agree within ~10%):

| | glibc malloc | layer malloc | glibc free | layer free |
|---|---|---|---|---|
| p50 | 64 | 37-45 | 92 | 82 |
| p99 | 3.4 k | 0.66-0.68 k | 9.0-9.3 k | 0.35 k |
| p99.9 | 18.2-18.8 k | 1.3-1.4 k | 58 k | 0.67 k |
| p99.99 | 46-48 k | 12.4-12.9 k | 133 k | 12.1-12.5 k |
| max | 0.45-0.66 ms | 0.51-0.75 ms | 0.6-2.0 ms | 0.32-0.50 ms |
| ops/s (workers) | 16.3 M | 40-42 M | | |

The maxima are host scheduling/first-commit noise, not allocator waits. The large thread: glibc run malloc max 0.1-0.3 ms, free max 1.8-2.2 ms;
layer run 0.05-0.15 ms / 0.02-0.14 ms (it no longer shares libc arenas with the workers). 16 workers: p99.99 71 k/224 k (glibc) vs 17.5 k/16.4 k.

### Cross-link
Session cross build of the compositor (`compositor/build.sh ps5` flow, scratch output dir) links with the option off and on. On: 162/1152/392/196
wrapped malloc/free/calloc/realloc call sites in the ELF, no `mi_*` in `.dynsym`, `ps5wl_{malloc,calloc,realloc,free,memalign,posix_memalign,
aligned_alloc,malloc_usable_size}` exported (for the DSO wrap). New imports vs off: `aligned_alloc memalign posix_memalign malloc_usable_size
environ wcslen`; the four allocator ones exist in the SDK's libSceLibcInternal stub. The SDK runtime in crt1 (`__rtld_*`, `so_open`, `sprx_open`)
calls libc through its own bound pointers and is not wrapped; its allocations are internal to it.

### Ownership between the executable and the Mesa DSOs
Rule: every free/realloc/usable_size reached through the wrap is address-routed, so the only fatal case is a NON-wrapped caller
(a Mesa DSO, libc itself, a Sony module) freeing or reallocating a pointer from the arena. Audited crossings (libgallium, libEGL, libGL,
libvulkan/RADV are the DSOs; static in the executable: compositor, wlroots, wayland, pixman, xkbcommon, pulse, libdrm, libepoxy, gpud with
vrend/vkr):
- Vulkan: `pAllocator` is NULL everywhere (Venus protocol decode sets `args->pAllocator = NULL`; wlroots passes none), so no allocation
  callback into either side. Arrays/structs the driver fills (`vkEnumerate*`, `vkGet*`, pNext chains, vkr decoder temp pool) are
  caller-allocated by the executable and only written. Host-image-copy `pData` and `VkImportMemoryHostPointerInfoEXT` pointers are
  loaned: shmem or the direct pool (`ps5wl_venus_alloc`), never the heap.
- GL/EGL via epoxy: strings are static, buffers (`glGet*InfoLog`, read-back) caller-owned, `glShaderSource`/`glBufferData` copy,
  mapped pointers belong to the driver. `glDebugMessageCallback(vrend_debug_cb)` receives driver-owned text and frees nothing.
- Exported payload symbols called by the DSOs (`ps5wl_gpu_budget_reserve/release`, `ps5wl_venus_alloc/free/ready/physical_of`,
  `ps5wl_scanout_wanted`) take scalars or a DSO-owned `struct ps5wl_venus_allocation` (the DSO `CALLOC_STRUCT`s it, the executable fills it).
- DSO exports called by the executable: `ps5wl_mesa_scanout_release(ticket)`: the ticket is allocated by Mesa and only Mesa frees it;
  the executable's own `ps5wl_gpud_scanout_ticket` is malloc/free on the executable side.
- Strings: `strdup` in vkr (`instance_name`), `asprintf`, `realpath(NULL)` come from libc and are libc pointers; the executable frees
  them through the wrap, which routes them to libc. `setenv` copies inside libc; `dlopen` copies its path.
- libc functions that take a caller heap buffer and realloc/free it internally would break: `getline/getdelim` (the SDK has none; the
  executable uses `deps/ps5/shim/getline.c`, which reallocs through the wrap), `reallocarray`/`valloc` (not wrapped: none used; a
  grep of gpu-server, compositor and the shims finds no `posix_memalign/aligned_alloc/memalign/valloc/reallocarray` caller).
- Sony modules imported (`sceAudioOut*, scePad*, sceKeyboard*, sceMouse*, sceNet*, sceKernel*`): handle/buffer APIs, no allocator
  callbacks, no ownership transfer of executable memory.
Without the DSO side no transfer exists: a production Mesa DSO allocates with, and frees to, the SDK allocator, so mixing never occurs.

### DSO side (`deps/mesa/build.sh ps5 --process-alloc [--profile-dso-alloc]`)
1. A separate prefix (`build/mesa/ps5-process-alloc[-census]/sysroot`), installed only beside a matching `-Dprocess_alloc=true` payload:
   every shared Mesa link (libgallium with RADV, libvulkan, libEGL, libGL, libGLES*) gets `deps/mesa/ps5_alloc_dso_wrap.c` compiled with
   `PS5WL_DSO_ROUTE=1` and `--wrap` of malloc, calloc, realloc, free, posix_memalign, aligned_alloc, memalign, malloc_usable_size
   (`cross/compiler.sh`, names from `PS5WL_MESA_ALLOC_DSO_WRAP_NAMES`); each `__wrap_X` calls the executable's exported `ps5wl_X`, bound at
   load from the payload's `.dynsym` like the census event `ps5wl_alloc_site_dso_event` (console-proven by the R53 census). With
   `--profile-dso-alloc` the same wrapper also reports census events and wraps mmap/munmap. The build audits every DSO: `ps5wl_malloc/
   calloc/realloc/free` strong UND with a dynamic relocation, and no SDK heap import left.
2. All-or-none: once the DSOs call `ps5wl_*`, their frees are address-routed too; a DSO left unwrapped that frees a layer pointer hands it to
   the SDK allocator (host: the `conformance/census_test.py` mutant "production Mesa beside a process-allocator payload" fails the test).
3. The exe/DSO pair must be built together; a wrapped DSO against an executable without the exports fails to load.
4. Why not interpose `malloc` itself: the DSOs import `malloc` from libSceLibcInternal through the SDK loader; whether an executable
   definition would win that binding is unproven on this loader, and SDK `__dlsym` rejects `RTLD_NEXT`. The `--wrap` route needs no such
   guarantee.
Host proof: `python3 conformance/census_test.py` builds the census executable and a stand-in DSO exactly as above in two configurations,
census and census+route (mimalloc 2.1.7 with the console flags), and runs every mutant against each.

### Open risks (only a console run can prove)
- Whether the stall holder is an executable thread or a DSO thread: the exe-only layer cannot help the latter. Run the stall sampler first.
  The sampler's kernel view (`vtest/gpud_stall_kproc.h`, host-checked on FreeBSD 11.4 and 14.4 by `tests/gpud-stall-kproc.c`) prints, per stall, a
  histogram of (`ki_wmesg`, lock name, thread name) over all threads of the process. The console refused `kern.proc.pid|INC_THREAD` (errno 2 on every
  call); the report then falls back to plain `KERN_PROC_PID` (the first thread) and says which sysctl answered. Plain `KERN_PROC_PID` needs a buffer
  sized by the reply's own `ki_structsize` (the console's is 1096 bytes, the SDK's 1088).
- PS5 kernel behaviour for a 1 GiB `PROT_NONE` anonymous mapping + `mprotect` commit in 64 KiB-multiple ranges at 32 MiB alignment, the
  per-thread one-page mmap, the SDK `sysconf(_SC_PAGESIZE)`, `arc4random_buf`/pthread keys inside start-up, and flexible-memory accounting
  of the reservation; any refusal disables the layer (init fails closed to libc) but a crash inside start-up would not.
- Arena sizing against the real thread count (watch `fallback_exhausted` in the two log lines); RSS never shrinks.
- Latencies above are a host with glibc; the console's SDK allocator and kernel costs are not measured.

## Venus ring telemetry and PC profiling

Release rings track batch wall time, bytes, top-level and nested command counts,
near-full pickup and matched notify-to-pickup, without timestamps on individual
commands or object/seqno locks. A window still reports native thread CPU time.
Vulkan output and per-command head/seqno publication are unchanged.

The profile is **on by default** (as the pf `power_trace` is), so a slow or hung load's log already says where the ring threads spent it: one batch in 256 is timed
(`gpud venus sampled_ops`/`sampled_slow`; a ring that batches rarely, the 16 KiB compile rings, is timed in full; a timed batch does not use the nested fast path
below, so 1/256 of the main ring's batches take the generic path) and the PC sampler covers every ring (`gpud venus pc ... op=<VK_COMMAND_TYPE>`: about 125
samples a second over all rings, each a signal to a ring thread inside a batch, reported every 10 s as the 24 hottest (ring thread, command, leaf PC) bins).
Measured on the Linux host (`tests/venus-pc-overhead.c`, 1 and 12 busy ring threads): the sampled threads' slowdown is 0.35% with all 133 samples/s on one thread
and within the ±1% run-to-run noise with twelve; not measured on the console. `tools/venus-pc-readout.py LOG --symbols DIR` turns the offsets into functions per command.
The offsets only mean something against the exact build that ran: the compositor logs one `census: module name=<n> base=0x.. end=0x.. build_id=<GNU build id>` line per loaded object (`ps5wl_census_module_line`,
once, from the 15 s memory sample) and the readout compares each module it symbolizes with the build id of the file in `--symbols`, refusing (exit 2, `BUILD MISMATCH` on stderr; `--force` overrides) when they differ.
It was added after a BL4 readout against pf189's objects of a pf184 run put a descriptor update in `vkr_context_create_resource` and sent a profile review down the wrong functions (the run's own `Bundle: build frontend`
line in the manager log, and the symbols that put the hot offsets in `vkr_dispatch_vkUpdateDescriptorSets`, gave pf184).  A log from before the lines is read with a note that nothing is verified.
The sampler's signal reaches ring threads inside any blocking call, so every call a ring or compile thread can be in was audited (`ps5_sampler_signal.h` has the rules):
pthread mutexes and condition variables (libthr return spuriously on a signal), `poll` loops (the sync-file wait retries), pipe/file reads and writes (SA_RESTART; the
log writers loop on EINTR) and the renderer's own `nanosleep`s (early return only re-checks a condition) tolerate it. `radv_ps5_sleep_us` (the winsys' poll-loop sleep,
Mesa 0125) now sleeps out the remainder. The console driver calls that may sleep in the kernel and whose EINTR handling is not ours, `sceAgcSuspendPoint` (it sleeps until
the GPU reaches the suspend point) and `sceAgcDriverSubmitDcb` (ring space) and the two AGC setters, run with the signal blocked (`RADV_PS5_SHIELDED`; a sample requested
meanwhile stays pending and is taken when the call returns); the direct-memory calls are VM operations that the kernel does not interrupt [INFERENCE: FreeBSD's vm_map lock
is not signal-interruptible; not checked against the console kernel]. Not audited: the console libraries' own internal waits (no source). `tests/venus-pc-eintr.c` sends the
signal 125 000 times a second to a ring thread inside each of those calls (5 mutants of the shield, the retry and SA_RESTART fail it).
Change it at gpud startup with `PS5WL_VENUS_PROFILE='64 1 0'`, or the same
three values in the PS5 host file `/data/inneros/venus-profile` (either one, even `0`, replaces the default; `0` is the way off): time every
Nth batch (2–65536; `0` disables), PC sampling (`1` enables), renderer
context filter (`0` covers every ring, the compile rings included). E.g. `0 1 0` collects PCs
without timing opcodes. An optional fourth value selects the descriptor/command
pool lanes for the filtered context: `0` (default) dispatches inline on the ring
thread, `1` runs the pool-width model inline, `2` runs pools on worker threads.
Lanes are off unless this value asks for them: forcing workers on every context
cost native SotTR 5–7× per ring command. Remove the file before launching a normal run. The
setting is host-only and isn't read by the guest. The PC profiler reserves
`SIGRTMIN+8` only when its process-wide disposition is default. It targets
only registered ring pthreads, temporarily unblocking the diagnostic signal
on those threads if they inherited a blocked mask. Compositor HALT
(`SIGUSR1`), watchdog (`SIGUSR2`) and the PS5 core's LKL kick (`SIGRTMAX`)
remain untouched. `gpud venus pc` records bounded leaf offsets and
example frame-pointer callers. Resolve offsets against the exact executable
and RADV build. Samples cover active batch wall time; separate blocked native
calls from execution and compare with the reported decoder CPU/wall ratio.
`sampled_ops` counts and inclusive spans describe only timed batches, not
all work; compare their distributions rather than adding them to batch time.

The stall sampler (`vtest/gpud_stall_sample.h`, built in by default, `SIGRTMIN+9`, handler without `SA_RESTART`) signals a worker or a lock holder that has sat in one request for
3 s, once per 5 s: with a hung GPU that is the thread waiting in `sceAgcDriverSubmitDcb` or `sceAgcSuspendPoint`, a kernel sleep whose EINTR handling is Sony's.
`ps5_sampler_shield_*` (`core/ps5_sampler_signal.h`, used by the Mesa winsys around those calls) holds off both samplers' signals, so such a thread is not interrupted: its sample
reports "signal not handled within 200 ms" and the signal is taken when the call returns. Test: `tests/ps5-sampler-shield.c`. Not run on the console.

### Stream-level parallel replay (default on, 3 workers)

`vkExecuteCommandStreamsMESA` replays on stream workers for every Venus context's
main 128 KiB ring: `VENUS_STREAMS_DEFAULT_WORKERS` (3) when the profile names no
fifth value, 2–8 for a fifth `venus-profile` value (`PS5WL_VENUS_PROFILE='0 0 0 0 5'`),
and 0 or 1 turn it off (`'0 0 0 0 0'`, the kill switch). It excludes lanes (a
non-zero fourth value wins) and, like lanes, is honoured with profiling off. The audited SotTR window spent
177 ms of 438 ms of ring time replaying 694 command-buffer streams of ~255 µs
(244k nested commands) and 261 ms on descriptor, pool and submit commands, all
on one thread; lanes lost because they synchronised about every 4 commands.
A stream is the unit here, so a worker runs one for ~255 µs without talking to
anybody.

The ring thread keeps every descriptor, pool and object command. A stream
whose first command is `vkBeginCommandBuffer`, `vkEndCommandBuffer` or a
`vkCmd*` on a live command buffer, with no reply requested, is copied from its
shared-memory resource (one read of guest memory; the snapshot is also what the
worker decodes) and queued with its command pool as owner
(`core/venus_streams.c`, glue in `vkr_streams.c`). Anything else replays inline
on the ring thread exactly as before: reply positions, more than 8 streams,
more than 1 MiB, an unknown or non-recording first command, and every stream
once a secondary command buffer has been allocated (`vkCmdExecuteCommands` names
buffers of other pools). Each worker owns a private decoder, encoder and
dispatch copy, takes no object lock (the table reads are lock free since 0148)
and replays only `vkBegin/EndCommandBuffer` and `vkCmd*`. A worker command that
is not on that whitelist, asks for a reply, or names a command buffer of
another pool is a protocol violation: the context goes fatal (the ring notices
even when idle).

Ordering, all enforced on the ring thread unless noted:

- **Owner FIFO.** Streams of one pool run in submit order and never together
  (Vulkan externally synchronises a pool); streams of different pools run in
  any order and concurrently.
- **Touch.** A ring command that resolves a command buffer or pool of an
  in-flight stream waits for that pool's streams (hook in
  `vkr_cs_decoder_lookup`).
- **Join.** Before `vkQueueBindSparse`, `vkQueueWaitIdle`, `vkDeviceWaitIdle` and
  every `vkDestroy*`, `vkFree*`, `vkTrim*` and `vkReset*` (except fences, events,
  query pools) the ring thread waits for every stream. A join is refused, and the
  command skipped, once the ring is stopping: streams may then have been cut short.
- **Queue submit is not a join** (0158). A `vkQueueSubmit*` waits only for the
  streams of the pools of the command buffers it names (the touch rule fires when
  the decoder resolves them), and a submit that names none (the fence and semaphore
  signals, about seven a SotTR frame) runs at once; a frame's streams therefore
  overlap the ring's descriptor work up to the one submit of their buffers. A touch
  that finds the scheduler stopping or cancelled makes the command fatal, as the
  join skipped it, so a submit never runs on a half-recorded buffer.
- **Descriptor pool reset.** Hot (5.6k per 625 ms), so it does not join unless
  the pool was created with `FREE_DESCRIPTOR_SET_BIT` (RADV then frees
  per-set host memory a worker's bind may read). Workers only use the native
  handles stored in the table, never a wrapper. A bind of a set that a reset
  removed after the stream was queued is dropped; the reset invalidates the
  recording, which Vulkan forbids submitting. The decoder tells such a miss from
  a bogus ID by a reset epoch that the ring bumps before every reset: no
  reset since the stream was queued means the miss is fatal as in the serial
  path.
- **Ordered.** `vkCmdResetQueryPool`, `vkCmdCopyQueryPoolResults` and the
  acceleration-structure and ray-tracing commands share state between pools
  (query feedback lists); a worker runs them only after every older stream
  finished.
- **Ring head.** It never passes the oldest unfinished stream's start, so the
  guest cannot reuse ring or stream storage, or see a command done, before its
  effects are complete. The producer and the worker that retires the oldest
  stream publish in order under one lock.
- **Stop and fatal.** Stopping aborts queued streams, lets a running one end at
  its next command, joins the workers inside the ring thread and leaves the rest
  of the batch unrun.

Limits: the ring thread still pays the copy, the joins of destroys and resets and
all descriptor work; commands from the context thread (not the ring) are not
joined, so a guest that destroys objects through the virtqueue while a ring
stream uses them has the same race it always had. Native recording on several
pools at once is new for the PS5 RADV winsys and has not run on hardware before the
mode became the default: the `gpud venus streams ...` line of the first run is the
check, and `venus-profile` `0 0 0 0 0` the way back. `gpud venus streams ...` logs jobs,
inline fallbacks by reason, joins, waits, dropped binds and worker busy time.

`tests/venus-streams.c` covers the scheduler alone, replays recorded command
mixes through the real ring and decoders serially and on workers and compares
every native command per object, the object table and the ring head (a monitor
thread checks the head never passes an unfinished stream), and exercises hostile
guests, the touch, join and reset rules, stop and fatal. `venus-streams --fuzz [walks [ops]]`
replays random walks over updates, allocations, recordings in every shape,
command pool and descriptor pool resets and submits (also empty ones) serially and
on 2–8 workers and compares them (1500 walks of 400 operations agree; the tests also
run clean under ThreadSanitizer: `setarch x86_64 -R`, a `-Db_sanitize=thread` build
of the gpud tree). `venus-streams --bench` measures the ring critical path on the
177/261 ms synthetic mix (1.4x serial to workers with a submit behind every third
stream), `--frame` on one pa-stage frame of SotTR (70 streams of 280 commands, 6.8k
updates, 4.3k allocations, 306 pool resets and 7 submits, calibrated to the
console's per-call costs).

Renderer object IDs use an open-addressed numeric table under the existing
context object mutex. IDs from recent Mesa are sequential; the index uses the
high bits of a multiplicative hash so it also handles aligned IDs from older
clients. Slots carry their keys directly. Pool reset leaves no tombstones,
and descriptor allocation checks and inserts each ID with one probe sequence.
The virtqueue's ring-seqno wait still uses the existing condition variable.
The renderer skips its mutex when no waiter is registered; the paired
sequentially consistent head publication and waiter registration close the
race with an arriving waiter. Head and replies become visible at the same
dispatch or lane-commit points as before.

Descriptor allocation uses the existing decoder arena for native handles and
wrapper pointers, then publishes the entire result under one table lock.
Successful pool reset unpublishes the set IDs before recycling a bounded 32
wrappers per pool; destroy releases both live IDs and the cache. Failed
allocation publishes no IDs and returns null output handles. Timed batches
also report `gpud venus descriptor` wall and thread CPU durations for wrapper
preparation, native allocate/reset/update and handle publication/removal.
These phases nest under their respective dispatcher totals; opcode timing
also includes wire decoding. Keep this diagnostic sparse: it calls the
thread clock only in selected batches and includes its measurement overhead.

### Hot recording commands of a replayed stream in runs (patch 0155, default on)

SotTR's frame rate is bounded by the one Venus ring thread (73–92 % busy). Stage 3 of its frame, `vkExecuteCommandStreamsMESA`, replays about 70 streams and
19.6 k nested `vkCmd*` commands (0.4–1.4 µs each on the console, ~14 ms). Where does the per-command cost go? Two host measurements on kvmhost (Ryzen 7 5700G,
`gpu-server/tests/venus-streams --cmdcost`, the native calls stubbed to nothing, and a RADV build whose PS5 winsys runs on Linux without a GPU recording the same
commands, ns per command):

| command | Venus decode + dispatch (generic) | RADV recording (host model) | Venus, fast path |
|---|---|---|---|
| draw | 26 | 26 | 5 |
| bind pipeline | 28 | 60 (alternating) | 9 |
| bind descriptor sets, 1 / 4 | 52 / 68 | 8 | 15 / 29 |
| set viewport | 25 | 8 | 11 |
| set scissor | 24 | 6 | 11 |
| bind vertex / index buffers | 32 / 28 | 9 / 4 | 12 / 10 |
| push constants, 16 B | 29 | 5 | 11 |

The generic path (generated dispatcher: header, switch, args struct, the objects lock taken and dropped, temp-pool reset, reply and fatal checks, handle replacement,
the handler's lane hooks) costs as much as RADV spends recording a simple command, and the sampler shows no one function in it: about 14 % is `memcpy` of the
arguments, the rest is thin spread over decode, lookup and table reads, and the objects mutex is ~6 ns a command. The console's 0.4–1.4 µs per nested command is
therefore mostly what RADV does on the console's CPU, caches and real command mix (the host model has no PS5 timing; no per-opcode PS5 profile exists yet), not
Venus decode: this change takes at most the dispatch share, an estimated 15–40 ns of every nested command (about 0.3–0.8 ms of the 14 ms, 2–6 %), and will not
by itself move SotTR's frame rate much.

What it does: `vkr_transport.c` decodes a run of up to 16 consecutive draw, draw-indexed, bind-pipeline, set-viewport/scissor, bind-vertex/index-buffer,
push-constants and bind-descriptor-sets commands straight from the stream into an array under one objects lock, and then makes their native calls in order. A
command is taken only whole and only exactly as the generated decoder would decode it: flags 0, a known handle of the right type, array markers equal to their counts,
counts up to 8 (push constants up to 128 bytes), the stream long enough. Anything else, and anything the decoder would refuse (unknown or mistyped handle, a marker
that lies, a short stream), ends the run before that command, and the generic dispatcher reads it, so its logging and fatal handling are unchanged. It is not used
with lanes, stream workers, a timed batch or while a pf capture window is open. `PS5WL_VENUS_PROFILE` (and `/data/inneros/venus-profile`) takes a sixth value, 1, to
turn it off. Descriptor sets are native handles on the ring decoder (`native_descriptor_payloads`), which the path requires.

Tests (`venus-streams`): `--parity` replays 300 random recorded scripts (valid commands of every kind, counts one past what the path takes, commands it does not
take) as they are, cut short, and with 1–3 flipped bits, 1500 streams (52 k native calls, ~1 000 refused by the decoder), with the path on and off, with a log of every
native call and its arguments; the logs, the fatal flag and the ring head must match. A second case swaps each handle field of each kind for a wrong-type, unknown,
null and set id. Mutants that drop the push-constants marker check or the type check are caught. `--cmdcost` prints the table above.

#### Console per-opcode costs, and what the host model cannot see (patch 0156)

The first console numbers for that table (SotTR benchmark, frontend pf160, the pf windows of the steady frames; `VIRGL_RING_NESTED_CMD_SUMMARY`, which is the
ring thread's own span per nested command, in-window) are not the host's 5–25 ns: `vkCmdBindPipeline` 1415 ns, `vkCmdBindDescriptorSets` 682,
`vkCmdBindIndexBuffer` 584, `vkCmdDrawIndexed` 458, `vkCmdBeginRenderPass` 4619, `vkCmdPipelineBarrier` 1989, against `vkCmdSetStencilReference` 101,
`vkCmdPushConstants` 126, blend constants 127, scissor 169. The commands that name no object but their command buffer cost 100–170 ns (the floor of one
pf-timed command, about 3× the host's); the ones that name a pipeline, a buffer, a layout or a descriptor set cost 4–14× that. The cost follows the number of
distinct objects named, not the work: the host model measures a hot working set (the same few objects in a loop), the console reads objects the guest wrote
frames ago, from memory with a far higher latency than the host's, shared with the guest's threads on the same CPUs (the placement section below: the guest's and gpud's threads are not confined to a few CPUs, as an earlier static reading of the loader's SYSTEM cpuset suggested). The ring thread is not preempted (thread CPU
time 14.8–15.0 s of every 15 s window, about 500 involuntary switches a window), and the pf clock reads are not what makes it slow: pf windows are open 3 % of the
time, and the ring's CPU per command over whole windows (1.07 µs, top-level and nested) matches what the in-window spans say.

0156 takes the two reads of cold memory the Venus side itself made out of the run. The native handle comes from the object table slot the lookup has just read
(`ref.native_handle`, the same value as `obj->handle.u64`), not from the Venus object (one dependent miss per pipeline, buffer, layout and set), and the run
(now up to 32 commands) starts the native objects' first lines (pipeline 4, layout 2, buffer 2, set 2) on their way while it decodes the rest, so the driver's
first reads overlap instead of stalling one object after another. `--cmdcold` replays 300 thousand pipelines and 300 thousand buffers at random addresses and streams
naming a fresh random 170 of each: generic 303–327 ns a command, runs 92–106, runs plus prefetch 82–88 on kvmhost (DDR4; the console's latency is higher, so more
is expected there, but nothing measured yet). `ctx->nested_fast` is a mode: 0 generic, 1 runs, 2 runs and prefetch (default); the sixth profile value 2 selects runs
without the prefetch, for an A/B on the console.

0157: with the stream workers on by default (`VENUS_STREAMS_DEFAULT_WORKERS`) the ring thread queues a stream instead of replaying it, so the ring's run path above was
not reached by the commands that matter; `stream_run` now offers every command to the same run path first. A worker takes a command only when the buffer's pool is the
job's owner (another pool is left to the generic path, which reports it and goes fatal as before), leaves a descriptor set the table does not hold to the generic path's
soft-miss rule, and takes no objects lock. The ring decoder with streams enabled still does not use it (its lookup joins the streams that own the buffer first).

0161 does for the descriptor commands (27 %, 13 % and 7 % of the ring thread's time for vkUpdateDescriptorSets, vkAllocateDescriptorSets and
vkResetDescriptorPool) what 0156 did for the recording ones: they name objects the guest and the driver wrote a frame ago, and the driver call reads them one miss after the
other (a reset walks the pool's sets down the driver's own list of sets, each miss hiding the next). Before the driver call: reset asks for the pool's live
wrappers, then the driver's set structs they name once those arrive (so a pool's 14 misses overlap and the unpublish finds its wrappers); allocate asks for the table
slots and leaf header its publish writes, the pool and layouts the driver reads, and the acquire of a wrapper asks for the next cached one; update asks for the set,
buffers, image views and samplers each write names. Prefetches only: no command's effect changes (host tests, venus-descriptor-pool, venus-lanes, venus-object-table and
venus-streams, also under ASAN/UBSAN, pass unchanged). Measured on kvmhost with the data a frame old flushed with clflush and the code left hot (a bench of the real dispatch with
fake natives that cost what RADV does on the host, and the host-model RADV's descriptor functions with their own set structs, pool, buffer, view and sampler flushed
as well): a frame's 306 resets, 4.3k allocations and 6.7k updates 2.68 -> 2.54 ms on the Venus side (2.40 with everything warm); the driver side 0.74-1.08 ->
0.59-0.65 ms (0.19-0.31 warm), the pool reset alone 390-460 -> 190-330 ns. kvmhost's latency is a fraction of the console's, so the console's gain is a multiple
of that (about 0.3 ms of a frame on the host); an A/B of the pf windows' VIRGL_RING_CMD spans for opcodes 77, 79 and 76 is the check. A full-cache-eviction model
(32 MiB written between pools) overstates the cost: it also evicts the code, and reset alone jumps to 3.5 us there.

#### Where the ring thread and the workers run (core/venus_place.c, patch 0160)

What the repositories and the captures say about CPUs, in the order of how sure it is:
- **Numbering.** The kernel's cpuset numbering is the reverse of the user's: internal = 15 − user (KNOWN_FACTS 28). BIG_APP/NATIVE_GAME may use user 0–12 (internal 3–15,
  "Game cores"), a SYSTEM payload user 9, 11, 13, 14, 15 (internal 0, 1, 2, 4, 6); internal 0–2 are the system-only cores where Sony's services run, and the CPU-mode gate
  refuses a class-0 thread internal 4 and 6 (PS5_AFFINITY_TEST §1; static analysis of kernel_1060.bin, the SMT pairs are not in the image: "(2k, 2k+1)" is the usual
  homebrew measurement). Clock: `HCPU_CLOCK` reports 3200 MHz on every reported core all through the SotTR session (pf129).
- **Not confined.** The core ran with `PS5WL_CPUS=all` (`ps5: stats: cpu-game state=all`: nothing narrowed, the guest advertises `lkl_vcpus = mp_ncpus` = 16). The lease
  sampler's `lease-long-running/-sched` lines name the CPU (`oncpu=`) of the host thread that holds a long lease: the core's kthreads (priority 68, FIFO), the lent
  holders (710), the guest's game and Wine threads (740–746) were seen on every internal CPU from 0 to 15 in the SotTR captures. So an earlier reading of the loader's
  SYSTEM set (gpud confined to internal 0, 1, 2: three logical CPUs, two cores) does not hold for this build: the guest and gpud share all the machine's CPUs under
  one run queue with exact priorities (PS5_SCHEDULER_RE). The ring thread's priority 700 beats every guest thread (740, lent 710) and loses only to the core's kthreads (68).
- **Unknown, and not measurable from any capture to date:** where the ring thread runs and how often it moves (its set was never read: `affinity_rc=34`, fixed in 53f32a5),
  which logical CPUs are SMT siblings, and what runs on the sibling of the ring's CPU (the pf host-thread samples carry no CPU or priority for the guest's threads: every
  `HCPU_WIDE` word is the "unavailable" value).

What gpud can do about it, and what it cannot. It can narrow its own threads' CPU sets (a plain affinity call on itself; a thread's set can only shrink, a CPU the gate refuses
would strand it, and Sony's services live on internal 0–2, so those are never requested and never fewer than two CPUs). It cannot keep the guest's threads off a CPU: they
belong to the core's kproc and endpoint processes, whose cpuset binding is deliberately unbound until it is console-proven (docs/ps5_p3/cpu_affinity.md: a wrong guess is a
kernel fault). So the placement below gives the ring thread and the workers a core of their own choosing and keeps the ring in one place (a warm L2 for its working set, no
migration cost, a core whose sibling the ring's own workers use rather than a guest thread); at priority 700 it takes the CPU from a guest thread the moment it wakes. It does
not make the ring's core exclusive.

**The CPU is a Zen 2 with two CCXs, and the placement now follows them (default on, console only).**  The PS5's CPU is 8 cores in two 4-core CCXs, each with its own 4 MB of L3
(8 MB in all, against the 16 MB of one Zen 3 CCX of the host model's 5700G), the two joined by the Infinity Fabric, in front of GDDR6 [INFERENCE: the console's own CPUID has not been read;
this is the Zen 2 part's published layout].  A thread that changes CCX leaves a warm L3 behind; a line shared by threads on both CCXs (the ring's head and tail, the descriptor wrappers and
table slots the ring writes and a worker or a submit reads, a command buffer a worker writes) crosses the fabric; and the working set of a frame's descriptors (4.3 k sets, their
wrappers, table slots and the driver's set structs, a few MB [INFERENCE: sizes not measured], with the buffers and views each update names) is of the size of one CCX's whole L3, which the game's own threads and the guest share.
This fits the cold-object pattern of the console costs above (objects 4-14x the cost of ones that name none); nothing here measures it yet.  The host model has one CCX with four times the
L3 and a fraction of the memory latency: **every host number in this file is an upper bound for the console's gain from anything that saves instructions and says nothing about what a CCX move costs**.

By default the ring and the workers are kept in one CCX.  `venus_place_apply` (the first ring thread or worker to ask) starts a one-shot probe: a helper thread moves itself to each CPU the
thread may use (never a system-only CPU 13-15, never the gated 9 and 11; it is waited for 100 ms at most) and asks the CPU what it is: rdtscp's IA32_TSC_AUX (which must equal the number it was
moved to, or the numbering is not the one the masks use and the map is refused), the core and node of CPUID 0x8000001E, and the CCX: the logical processors that share the L3 (CPUID
0x8000001D, cache level 3) give the shift of the APIC id.  One `gpud venus topo cpu= aux= apic= core= ccx= node= l3_share=` line per CPU and a `gpud venus topo probed= cpus= numbering_mismatches=`
summary say what the console reported.  `auto` then takes the CCX that holds the most CPUs the thread may use (a tie: the higher id), gives the ring that CCX's highest core (both SMT
threads), the workers the next two cores of the same CCX, and logs `gpud venus place role= ... ccx= node= topology=ccx ccx_set= best_ccx= default=`.  Without a map (CPUID leaves absent,
the probe not done in 100 ms, a CPU of the pool unknown) it falls back to the old guess of SMT pairs (CPUs 2k, 2k+1: ring 6-7, workers 4-5 and 2-3 on the console's 0-12 less the gated 9 and 11), which is
what the console's own map gives (next paragraph).

**Does pinning the ring to a core pair cut its per-command cost?  No, in the model; the default is now the whole CCX for the ring (`tests/ring-bench/place-bench.c`).**  A ring thread replays frames
of commands (a table slot, a 96-byte object, the driver's 192-byte struct, a store, ~100 ns of arithmetic, a frame touching a random 4000 of 30000 objects, so most lines are a frame old), sleeping 20 us
between batches of 32 while 0, 8 or 14 vCPU-like threads (3 MiB walked for 400 us, asleep 200 us) run, on kvmhost (Ryzen 7 5700G, 14 online CPUs, the SMT pair 5/13 for the pinned ring).  Per command, ns:
free / pinned to the pair / pinned to a CCX-sized set of 8 CPUs, the ring at a priority above the competitors (the console's 700 against 740) and the layout compact: 8 competitors 388-394 / 395-422 / 394-405;
14 competitors 407-449 / 433-462 / 384-457.  Pinned to the pair it is 0-7% slower, never faster; at default priority 8 competitors cost it 4-15%, 14 are within 2%; with no competitor the pair loses up to 20% (a busy
sibling thread of the pair; the host's background load).  The ring migrates 0.5-0.9 times per 1000 batches at the higher priority anyway (up to 77 per 1000 at the same priority), so there is no L2 to keep warm that
the scheduler does not already keep, and a free ring picks an idle core where a pinned one shares the pair with whatever runs on the sibling.  Only a competitor-free pair (pin-excl, which gpud cannot arrange:
it cannot narrow the guest's threads) helps, 10-15% at the same priority.  The host has one L3, so this says nothing about what crossing a CCX costs on the console: that is why the ring is still kept in a CCX
(L3 locality), but now gets the whole CCX instead of one core pair (`ring=auto` still gives the pair; the workers keep their two cores); `off` remains the kill switch.  The same bench's layout runs, ns per
command with 8 competitors: objects scattered by a fragmented heap 588-694, objects and driver structs in two contiguous arrays (what size-class slabs give) 483, one arena with each object next to its driver
struct 372-417: the slab recovers about half of what a compact layout could, the rest needs the driver's own struct next to ours, which Mesa allocates (not ours to place).  A ring-owned arena for the vkr
objects and wrappers alone is therefore not worth a lifetime change in vkr; size-class slabs in front of the heap (the small-object slab) are the part that is.  All numbers are a model on a host with a
quiet-ish background (load 3-4): repeat runs differ by up to 10%.

**The console's numbering** (read from the `gpud venus place` lines of the BL4 run, which log the rdtscp number and the APIC id of the CPU each thread was on, verdict=off): `current=1fff` is the numbering of the SDK's pthread affinity calls
(user CPUs 0-12); rdtscp's aux is that same number; the APIC id is 15 - aux (aux 0 -> apic 15 core 7, aux 2 -> apic 13 core 6, aux 4 -> apic 11 core 5), so CCX 1 (APIC 8-15) is CPUs 0-7, CCX 0 is CPUs 8-15, the SMT pairs are
(2k, 2k+1), the system-only CPUs are 13-15 and the gated ones 9 and 11 (internal 0-2 and 4, 6 in `docs/PS5_AFFINITY_TEST.md`, whose raw cpuset syscall counts the other way).  The first version of this change had both masks in
the kernel's numbering (0x7 and 0x50): on this numbering it would have excluded three real Game CPUs and could have put the ring on the gated CPU 11.  Fixed (0xe000 and 0x0a00) with the tests below, which fail on the old
masks.  With the map the rule gives CCX 1 (eight usable CPUs against three: 8, 10, 12), the ring on CPUs 6-7, the workers on 4-5 and 2-3.

`PS5WL_VENUS_PLACE` or the line of `/data/inneros/venus-place` (either one, even an empty one, replaces the default): `off` (the kill switch: nothing probed, no thread moved), `auto`,
`ccx` (each role the whole CCX), or per role `ring=<mask>|auto|ccx|off workers=<mask>|auto|ccx|off`, masks in the SDK's numbering (what `current=` of the place line prints; the Game CPUs are 0-12).
Elsewhere than the console nothing is on unless asked.  Placement keeps a thread in a CCX; it does not make the CCX exclusive.

**The proof on the first run.**  Each 15 s ring window logs `gpud venus cpus ctx= ring= cpu=batches/busy_us/kib... ccx=batches/busy_us/kib... place: samples= migrations= (x/s)
cross_ccx= (y% of migrations) unknown_ccx= ccx=0:n,1:n` (the CPU rdtscp reports at every batch end; a CPU no thread had been on is asked what it is the first time, so `ccx=` is by the map
and `?` only where the CPUID leaf is missing), and the streams report adds `gpud venus workers place ctx= ring= up_s= samples= migrations= ...` for the workers' jobs, all workers together,
since the scheduler started.  What the ring and the workers must show: one CCX in `ccx=`, `cross_ccx=0`, migrations only between the CPUs of one core or CCX (`migrations` per second
is the cost of what is left).  What these lines cannot show is the guest threads that write the ring.

**The guest's threads (what the core can and cannot do).**  The guest's vCPU threads (endpoint and lease threads, 740/710) and its kthreads are the core's: `PS5WL_CPUS=game` (default)
confines them at BOOT to the 13 Game CPUs (user 0-12, internal 3-15, docs/PS5_AFFINITY_TEST.md), `all` to nothing; the policy only ever intersects a thread's own set, and a per-thread cpuset call on
another thread (what would pin the game's render thread's vCPU next to the ring) is the thing docs/ps5_p3/cpu_affinity.md says not to bind until a lock-safe peer-target call is proven.
So today nothing keeps the thread that writes the ring in the ring's CCX: it shares the 13 Game CPUs with everything else (the ring's CCX has the 8 CPUs 0-7, the other the Game CPUs 8, 10, 12 and the gated 9 and 11).
The options, in order of how much they ask of the core: (1) none, the ring's CCX is where most of the Game CPUs are anyway; (2) a BOOT set that is one CCX
(`PS5WL_CPUS` taking a CCX mask: the guest would advertise 8 CPUs, not 13) so the writer, the ring and the workers share an L3, at the price of the game's other threads; (3) the
peer-target call.  (2) is a core change and a game-parallelism trade, so it is an experiment for after the first logs, not a default; see local://venus-dispatcher-plan.md.

`tests/venus-place.c` (meson test `venus-place`): the parser (the bare words, `ccx`, the kill switch), the pair guess, 30 decisions on the console's numbering (system 13-15, gated 9 and 11), the topology rule over six synthetic layouts (the console's
CCXs, CCXs alternating by core, reversed ids, no SMT, three CCXs) and seven CPU sets (the ring and the workers always in one CCX, the CCX with the most CPUs, a core never split
between ring and workers while there is another, a partial map refused), the tallies (migrations, crossings, an unknown CPU never a crossing, the format, the ring's per-batch note), the real
affinity calls on a Linux thread, and the probe against the machine it runs on (every answer's number is its own, and two CPUs share a CCX exactly when the kernel's
`cache/index3/shared_cpu_list` says they share an L3: 24 CPUs of a WSL guest, 14 of kvmhost's 5700G; neither host has two CCXs, so the multi-CCX grouping is covered by the synthetic layouts only).
Seven mutants (the map ignored, a partial map accepted, the tie to the lower id, crossings never counted, a one-CPU ring, workers on the ring's core, a wrong APIC shift) are caught; one,
the unchecked TSC_AUX numbering, is not (no host fails that check).

### Ordered pool lanes

The first 128 KiB ring per context uses ordered pool lanes unconditionally.
The two native workers start when a wave has independent work in two pools,
including one command pool and one descriptor pool; single-pool waves stay
inline. Descriptor updates and resets depend on prior command recording,
and subsequent commands wait for those mutations, not for unrelated
descriptor allocations.
The three `PS5WL_VENUS_PROFILE` values above control diagnostics only and cannot
disable the lanes. Compiler threads already have separate Venus TLS rings:
the primary ring's descriptor and command recording, not compiler-ring
pipeline creation, is the serial bottleneck in pf8. The console must still
establish whether lane worker overlap improves frame latency.

One selected 128 KiB ring per context can stage at most 256 actions and
32 KiB of typed records. Native workers see only translated native arguments,
with variable arrays copied into the bounded arena. Command pool operations
stay FIFO; descriptor reset and async allocate close their own pool until
the parser commits the new namespace. Lookups that can use pending set IDs
drain first. Multi-pool descriptor writes and copies, unsupported structures,
submit and reply-generating calls drain before continuing on the existing
path. TLS/control object lifetime changes
cannot overtake an active wave; no lifetime guard is held across a ring wait
or a native submit. A worker never owns a shared decoder, reply encoder or
indirect stream mapping.

Only the parser publishes contiguous completed heads, after updating
descriptor identities and finishing the outer indirect stream. Forced
stop discards unstarted calls, joins any admitted native calls and publishes
no remaining head or reply. `gpud venus lanes` reports wave and job counts,
jobs from two-pool waves, maximum wave depth and P50/P99 upper bounds from
one in 64 deferred heads (seal to publication). This does not itself prove
an FPS gain; sampled op timings can cover staging, and the ring thread clock
excludes worker CPU. Descriptor wrappers survive reset up to the pool's peak
live count and are freed on pool destruction rather than being reallocated
every frame. RADV also recycles the raw storage for freeable descriptor sets.
The PS5 Mesa disk-cache path copies or takes ownership of each write in a FIFO;
up to four existing cache workers drain it. A full worker queue cannot block
pipeline creation or silently discard entries. Console startup/shutdown logs
and repeated-run hit rates establish actual cache persistence.

## VirGL execution and backing ownership

- Each vtest stream owns its guest context and renderer object tables. EGL
  current-context bookkeeping is thread-local. The registry publishes IDs
  and attachments, owns lifecycle and ctx0, and still protects decoder
  metadata and native fallback paths that cannot prove their access sets.
  Caps are immutable after initialization. Shader compile/link (0056) uses a
  bounded share-group helper while the submitting context keeps its references;
  shader translation and audited draw/dispatch/clear work use the guest owner.
- A submit conservatively claims all its live shared and inherited references
  before entering an audited span. A native binding can outlive an UNREF;
  its reservations follow the old generation, not whichever resource later
  receives the same wire ID. Venus SHM aliases share their file-identity
  reservation across IDs. Query publication advances a context-specific
  watermark before its covering fence can retire.
- A sampled Venus alias is read only after its producer context admits the
  read (0125/0127/0132). When it cannot (the producer context is gone, e.g. the
  game exited while the compositor still draws its last window frame, or it is
  fatal), that one use is skipped (0153: the draw, or the copy/blit) and the
  consumer context stays healthy. It is never a vrend context error: that error
  is sticky, every later stream of kwin's context is rejected, the guest polls
  its failed GL query read-backs (TRANSFER_FROM_HOST_3D, 0x1205) at ~14.7k/s
  and the desktop never presents another frame.
- The owner does ordinary draws, copies, clears, inline uploads and native
  fencing; the shader fallback blitter instead owns its shared EGL
  context/program cache. The registry still guards unmodeled native access:
  externally exported or GBM/EGL images, compressed/GLES copy fallback,
  guest-page iov transfers, and shared or legacy pinned storage. The deferred
  single-context fence prefix still flushes before admitting a second context.
- Resource preparation reserves its generation before touching GL, and
  exports/standalone transfers hold a backing reservation across native use.
  Detached ordinary GL storage is destroyed on a helper. A pinned buffer
  can use the helper only with native idle proof on its sole owner and one
  remaining pipe reference. RAMMAP retains its token until the provider
  confirms UNMAP; failed unmaps and unproved writers never authorize reuse.
- Venus bridge context I/O has its own framing lock. The control socket
  serializes create/destroy records, but a closing context drains on its
  own worker. RESET and shutdown still require all generations drained.
  Registry locks protect publication and pins, not callbacks or waits.

### Persistent graphics-program binaries

Patch 0071 caches nonseparable vrend graphics programs under the launcher's private `XDG_CACHE_HOME/vrend-programs`
(the same native-cache root used by Mesa/Zink/RADV). The key includes every generated GLSL stage and link-affecting
transform-feedback, fragment-output and vertex-input binding; Mesa also validates the binary against its driver build.
Each of 1024 direct-mapped slots is replaced atomically and is limited to 2 MiB, bounding retained data to 2 GiB.
Cache loads create fresh program objects, rather than sharing programs with stale uniform values across guest contexts.
Unavailable formats, missing/invalid files and failed loads fall back to normal GL linking. Separable programs keep the
existing link path. The first link still runs synchronously, and Zink pipeline creation at draw remains independent.


## P-MEM: per-request buffers are pooled, and the allocation counters (2026-11-24)

Problem (R43t, `own-vmmap`): the compositor process's anonymous map grew by ~0.2 region of 64 KiB..1 MiB (~150 KiB on average) per GL transfer/submit,
2955 -> 8725 entries in 107 s, and none of it came back after the client exited; 7/7 sessions that crossed ~4000 entries entered the host-wide stall regime.
The regions are not RAMMAP windows, BOs, Venus pool or SHM (their counters were flat); the executable made none of them itself (mmap census 0).

What the host shows (`conformance/pmem.py`, vrend over Zink over the RADV PS5 winsys in its host model, the console's in-place route, ATTACH_RUNS split into
16 KiB runs because the console's guest pages are scattered; `conformance/tools/pmem_trace.c` counts every malloc/mmap/mprotect call site of the server):
the only allocations of 64 KiB or more that happen once per operation are
1. **vrend's repack buffer**: `vrend_renderer_transfer_write_iov` (`num_iovs > 1`, compressed, BGRA, odd strides) mallocs the transfer's size, copies the box out of the
   iov array, hands it to GL and frees it: 0.47 per upload, plus 0.05 per read-back (`vrend_transfer_send_readpixels`, `_getteximage`, the copy fallback), sizes 64-256 KiB
   in the host mix. Every in-place transfer on a fragmented guest backing takes this path (`vrend_decode_transfer3d` passes the resource's whole iov array).
2. **the vtest request buffer**: `client_main` mallocs `h[0] * 4` bytes for every request (a SUBMIT_CMD2 with a few thousand draws is 200 KiB) and frees it after the command.
The RADV command streams (80 KiB at creation, 160 KiB..1 MiB chunks on growth) are bounded per command buffer (the newest chunk survives a reset); Zink's BO
slab arrays are ~1 allocation per 100 operations (34-371 KiB, `bo_slab_alloc_normal`; RADV BO creation 1 per 10,000 transfers): not per-operation growth, left as is (they remain in the model's residual +1 % of regions). The code frees all of the above on every path, so "never returned"
means the console's C library keeps freed blocks of that size: an assumption (the SDK allocator's policy is nowhere in the repo), testable on the console with the counters below.
glibc returns them at once, so on the host the old code is flat unless the allocator is replaced by `conformance/tools/pmem_retain_model.c`, a MODEL in which every
malloc of 64 KiB or more is a region of its own that free() never returns (that is what R43t looks like). Under that model the old code grows with the load.

Fix (unconditional): one pooled buffer for each.
- vrend patch 0063: one transfer scratch (`vrend_scratch_get/put/trim`), grown to the largest request up to 16 MiB (the socket path's request limit), lent to one transfer at a time (a request while it is lent,
  or one above the limit, is an ordinary malloc), freed when any vrend context is destroyed and with the renderer.
- `vtest.c`: a per-connection request buffer (`payload_get/put`), grown to the largest request up to 1 MiB, one-off malloc above that, freed with the connection.
- Venus pool: GPU read/write access is granted once for a whole chunk when it is mapped (`ps5wl_venus_grant_gpu`, at prepare and at every growth); `ps5wl_venus_gpu_granted()`
  tells RADV's host-pointer import (Mesa patch 0025, dlsym; the session ELF exports it) to skip its per-allocation `sceKernelMprotect`, which split the chunk's map entry at every
  allocation boundary and was never undone. A refused chunk grant leaves the chunk CPU-only and every import grants its own range as before. Not exercised on the console.

Counters (default off; `gpu-server/build.py ps5 --pmem-stats`, `compositor/build.sh` `PS5WL_GPUD_PMEM_STATS=1`, `launcher` `GPU_PMEM_STATS=1`, host `meson -Dpmem_stats=true`):
`gpud pmem ...` lines every 15 s from the PS5 watchdog (a reporter thread on the host test build) and once when the last client is gone: per site
`ops big req_bytes heap_allocs heap_frees live live_bytes peak_bytes`; `radv` (BO create/destroy/live, direct-memory allocations, imports, GPU grants/skipped/failed/revokes,
command stream chunks, submissions; Mesa patch 0025, always counted in the winsys, read by dlsym); the GPU budget live/refused per kind; and `vm_map` (entries, anonymous
regions, those up to 256 KiB). The console's existing `own-vmmap` line stays the entry-count series. Nothing prints from the transfer/submit/fault paths.
`tools/pmem-readout.py LOG` prints the series (entries, anon_le256k, per-site ops/heap_allocs/live, radv BO/grants) and the verdict from a 9530 log.
Reading them on the console: `vm_map anon_le256k` must stay flat while `vrend-upload-temp ops` and `vtest-payload ops` climb, their `heap_allocs` stay a handful, and after
the last client `heap_allocs == heap_frees`, `live_bytes == 0`. If the map still grows with those flat, the owner is elsewhere and the `radv` line (BO churn, grants) is next.

Host proof (`conformance/pmem.py`, `gpu-server/tests/pmem-mutants.py`; both run the built tree and fail on a broken fix):
`env/run python3 conformance/pmem.py --gpud build/pmem/b-new/gpud-host-inplace [--model] --transfers 20000 --warmup 10000 --sessions 2` (build the gpud with `gpu-server/tests/pmem-build.sh NAME`);
`gpu-server/tests/pmem-mutants.py` builds six failing mutants (scratch always malloc, scratch never trimmed, request buffer always malloc, request buffer leaked, pool grant per
allocation, refused grant reported as granted) and requires each to break its proof.

Not covered: the SDK allocator's behaviour itself, Zink's batch-state/descriptor-pool lifetime on a real GPU (completion is asynchronous there), and everything on the Venus path other
than the grant (the Venus pool is already the in-tree pooled design).

### P-MEM allocation census and vm_map entry census (diagnostic, default off)

R43t and R45 (console, after the pools above) grew the compositor process's anonymous map by ~10,000 regions of ~120 KiB that no counter owned
(`counted sites ~570 allocations against +10,418 entries`, `executable-made mmaps overlapping them: 0`). The census answers "who holds them" instead of guessing:

* `common/census/ps5wl_census.{h,c}`: every heap block (`malloc`/`calloc`/`realloc`/`posix_memalign`/`aligned_alloc`/`memalign`, size = `malloc_usable_size`) and
  anonymous `mmap` attributed to a site = three frame-pointer return addresses (module + offset); per site live count / live bytes / alloc / free and a
  live size-class histogram; a 64-way sharded pointer table matches every free to its allocation (cross-module frees included). Nothing is allocated,
  printed or thread-local in a hook; a busy shard lock is spun ~16k pauses, then the event is dropped and counted (`missed_lock`, `unmatched_free`,
  `table_full`, `site_full` are all in the report: a census with drops says so).
* `compositor/src/backend/ps5/alloc_site.c` (`-Dalloc_site_profile=true` or `-Dalloc_census=true`, `PS5WL_ALLOC_CENSUS=true` for `compositor/build.sh`): the executable's own
  allocator calls (compositor, wlroots, libwayland, gpud, vrend, vkr, pixman: all linked statically) are routed by GNU ld `--wrap`; the Mesa DSOs
  (libgallium, libvulkan, libEGL/GL) call the executable's exported `ps5wl_alloc_site_dso_event`/`_module` through `deps/mesa/ps5_alloc_dso_wrap.c`, linked by
  `deps/mesa/build.sh ps5 --driver=radv --profile-dso-alloc` (separate prefix `ps5-alloc-site/sysroot`; `-fno-omit-frame-pointer`, no sibling calls). Scope line in every
  report: libc-internal mappings and libc++/other DSOs that bind to libc directly are not attributed; the comparison below tells whether that matters.
* `host_memory_sample()` (session_ps5.c) emits `census: totals|live-classes|top-live|top-growth|top-churn` every 15 s, all session long (the old idle audit
  stopped after 90 s), next to `own-vmmap`. `tools/census-readout.py LOG [--from N --to M]` prints `anon_resident` against `heap_live + map_live` per sample (the
  live-vs-retained verdict: share near 1 = live allocations with the owners listed; near 0 = freed blocks retained by the SDK allocator or memory made outside the hooked callers) and
  the live-bytes growth per site between two samples.
* `common/census/ps5wl_vmcensus.{h,c}` (vm_map ENTRY census, fed from the same `KERN_PROC_VMMAP` read): `vmcensus: entries=… new_since_last=… adjacent_same_attrs=…`,
  the entry histogram by span class x protection x `kve_type` x flags x named-object, the most common adjacent (prot, type) pairs, and for the newest
  entries (not present in the previous sample) start/end/len/prot/offset/resident/private/ref/shadow counts and the gaps to both neighbours. Entries of one allocation
  are not adjacent siblings of alternating protection (a `PROT_NONE` guard pair or an `sceKernelMprotect` split shows as `adjacent_different_attrs` growing with `new_since_last`).

Host proof (all executed): `conformance/census_test.py` (exact-count fixture over the core, an executable linked with `--wrap` plus a stand-in DSO linked with the real Mesa
wrapper object, 11 mutants killed); `conformance/census_gpud_test.py` (real gpud under the canvas-style load with `conformance/pmem.py --census`: unmutated census growth
0.00 MiB over the 8,000-transfer window and census live heap within 10 % of glibc's own in-use figure; the mutant that leaks the per-request buffer shows +5.7 MiB and its top
site resolves to `payload_get`). `tools/census-readout.py` reads the host `census.log` and the console log alike.

`gpud pmem blob n=… slow_ge100ms=… sum_us[lock_wait alloc reserve vkr publish] interval_max_us=… ctx=… steps_us[…]` (same knob, every report): `gpud_core_blob`
(Venus `RESOURCE_CREATE_BLOB`) timed by step: waiting for the Venus core lock, the record calloc, the host quota reservation (guest SHM blobs), `vkr_renderer_create_resource`,
publishing under `cb_lock`; totals since start and the slowest blob of the interval with its steps (reset per report). R57 had blobs that held the core lock 15.5 s/24 s
inside the blob call with 2.8 ms CPU; the line names the step. Host proof (`gpu-server/tests/blob-timing.py GPUD_HOST_INPLACE` on a `tests/pmem-build.sh` gpud): 5 blobs give `n=5`; a mutant without
the record gives `n=0`; a mutant sleeping 150 ms before vkr reports `slow_ge100ms=5` and `vkr=150070` us with every other step 0.

## P-MEM: the per-draw growth, the threaded context, cross-thread frees and descriptor 2 (2026-11-25)

What the console shows (the user's sessions on the R45b installer, collector log `r4s4r45c-evidence/9530-native-compositor-R45c.log`, and R45): the compositor's anonymous
map grows ~200 bytes per GL draw in the workloads that upload buffer data per draw (Half-Life in game: ~1 new <=256 KiB region, ~120 KB, per 600-draw
`SUBMIT_CMD2`, ~110 MB per 15 s; Firefox `anim.html`: ~200-240 B/draw; Steam's webhelper start-up) and not in those that do not (Half-Life's menu, 60 fps of one draw:
`anon_le256k_bytes` constant for 16 minutes; GTA III through Wine: 21 M draws, +1,500 entries). Shader compiles are absent from the growth windows (`shaders=0/0 links=0/0`).
The multi-second stall regime started, in 10 sessions, when the compositor's anonymous + GPU direct memory reached 2.5-2.95 GB (`gpud pmem vm_map anon_bytes` +
`budget direct_live`); sessions that stayed below ~2.2 GB had none (the mechanism behind that ceiling, page allocation waits under memory pressure, is inferred: the
stalled submit thread sleeps in the kernel, not interruptible, with 3-55 ms CPU in 2-33 s).

What the host rig shows (`conformance/drawgrowth.py`: real gpud, vrend over Zink over the RADV PS5 winsys host model, Mesa virgl client `conformance/tools/drawstorm.c`
in Half-Life / WebRender / shader-variant shapes, the census with cross-thread frees): with glibc nothing grows per draw (live 0.9 B/draw), but every buffer invalidation
(a guest upload over a whole busy buffer) makes the gallium threaded context (`u_threaded_context`, `tc_invalidate_buffer`) create a fresh pipe resource on the vrend worker
(a cache-line aligned `zink_resource`, its `zink_resource_object` and a `VkBuffer`) that the driver thread frees: 0.67 cross-thread frees and 382 bytes per draw in the
Half-Life shape, 92 % of everything allocated in the window.  With `GALLIUM_THREAD=0`: 0.005 and 0.3 bytes per draw, the same frame time (HL 2.23 vs 2.26 s per 180k draws;
WebRender shape 99 vs 85 s), 30 % fewer allocations.  Under `conformance/tools/pmem_xthread_model.c` (an ASSUMED console allocator that never reuses a block freed by
another thread) the same load keeps 386 B/draw with the threaded context and 0.3 B/draw without it.  Shader compiles are a second cross-thread churn: one new GLSL program
costs ~540 KB of cross-thread frees (NIR's GC slabs freed by Zink's compile threads; ~120 KB with `ZINK_DEBUG=nobgc`, at 1.5x the compile time); program and variant
caches themselves are bounded (live +0.3 B/draw once the 192 fixed-function variants exist).

Changes: the compositor sets `GALLIUM_THREAD=0` with `mesa_glthread=false` (vrend binds a context and fences every request, which drains the threaded context anyway), and
drains descriptor 2 in-process (`ps5log_drain_stderr`: a non-blocking pipe and a discarding thread; RADV's PS5 winsys prints up to two lines per sync-file export to stderr
under its queue's sync lock, ps5log mirrors every line there, and nothing reads it on the console).  The census counts cross-thread frees (`xfree_n/xfree_bytes` in
`census: totals`, per site in `top-xfree`, per size class in `census: xfree-classes`) and, in census builds, `census: stderr-drain bytes= lines= last=` per sample;
`tools/census-readout.py` prints `d_anon / d_xfree`.  Whether the console's libc keeps cross-thread frees is NOT measured: the census run decides it (anonymous growth
tracking `xfree_bytes` while census live stays flat), and the `GALLIUM_THREAD=0` run decides whether the per-draw growth stops.

Host proof (executed): `conformance/drawgrowth.py --mode hl --tc on --expect growth` PASS (the R45b behaviour: 382 B/draw cross-thread) and `--tc off --expect flat` PASS
(0.3 B/draw); the same pair under `--xmodel` PASS/PASS (386 / 0.3 B/draw retained); `conformance/census_test.py` 16/16 mutants killed (5 new for the cross-thread counters);
`common/ps5log/test/drain-test.py` PASS, 2/2 mutants (no drain: the writer blocks on an unread descriptor 2; blocking descriptor 2).

Console result (R52 run 2, `r4s4r52-evidence/analysis-run2.md`): REFUTED.  With `GALLIUM_THREAD=0` in effect (libgallium queue threads 7 instead of 50-60) the map grew
as with the threaded context (9,880 entries / 1.67 GB anonymous at ~307 s vs 9,893 / 1.68 GB at ~283 s); descriptor 2 was drained and the stall came anyway.
`GALLIUM_THREAD=0` stays, for another reason: all five R45b compositor SIGSEGVs were in Zink under the threaded context's `tc_batch_execute`, so it removes that
crash class (not yet observed over enough console time to call it proven).  The
census of the executable's code holds 31.8 MB live and 33.7 MB of cross-thread frees over the session, so the ~1.08 GB of 64-256 KiB regions belong to the Mesa DSOs,
Sony libraries or libc's own heap.  That run's installer embedded the production Mesa (the desktop target's containerised sub-make did not receive
`VULKAN_LIBRARY`/`GALLIUM_LIBRARY`; fixed in `launcher/Makefile`, which now also refuses a mismatching embed), so Mesa sites were not counted; the R47c census stage
has the same defect.  The stall itself: the virgl-lock holder and the compositor's main thread were both waiting in Sony libc's heap (`calloc`/`free` ->
`sceLibcMspaceCalloc`/`sceLibcMspaceFree` -> libkernel mutex), the holder inside GLSL linking (`gl_nir_lower_optimize_varyings`, `st_finalize_program` ->
`nir_sweep`) with `links=0` in the submit counters.  Census builds now also print `census: libc-heap` (Sony libc `malloc_stats_fast`: heap bytes held vs in use)
and `census: vm-stats` (the console's `vm.stats.vm` page counts) every sample.

## P-MEM: linked programs and compiled shader objects (2026-11-25, held patch gpu-server/core/patches/0064-…patch.held, NOT applied)

R53 (stage A2, census Mesa actually instrumented, `r4s4r52-evidence/9530-native-compositor-R53.log`): Sony libc held 1.39 GB with 1.39 GB in use (a holder, not
allocator retention); the census named it: ~7,900 linked GL programs alive in gpud (15,892 stage programs from `gl_nir_link_glsl`) and their NIR, ~790 MB of
`gc_alloc_size` slabs plus the GLSL-to-NIR output of the compiled shaders.  Why it accumulates: guests keep their shader objects (KWin, Plasma, browsers, a game's
shader set, Mesa's fixed-function cache), every vs/fs/... combination they draw with is one linked program in vrend, and vrend kept each variant's GL shader
object for the variant's whole life, so Mesa kept that shader's GLSL IR and NIR (`glsl_to_nir`, freed only when the shader object goes).  Zink and st already
drop their working NIR after the first variant (serialized copies stay).

Patch 0064 (vrend; held: the `.held` suffix keeps it out of `gpu-server/build.py` and `tests/pmem-build.sh`, which apply every `core/patches/*.patch`):
- Shader-object half (host-proven below): program lookups key on a per-variant serial instead of the GL shader name.  A non-separable variant is compiled
  only when a program is linked from it, and after the link it is detached from the program and kept compiled only while it is among the 256 most recently
  linked variants (`VREND_COMPILED_SHADER_CAP`); older ones are deleted (Mesa frees their IR and NIR) and compiled again from `glsl_strings` if a new
  combination needs them.  Separable variants are unchanged.
- Program-cap half (NOT proven, stopped): linked non-separable graphics programs in one LRU with a hard cap (`VREND_PROGRAM_LRU_CAP`).  Evicting a program
  frees its GL objects, but the host measurement showed Zink's per-program state (zink shaders, SPIR-V, `zink_gfx_program`s) surviving the eviction; the cap
  is not part of any build.
The design direction instead: the second GL stack in the compositor process (vrend + Mesa GLSL + Zink) is the root problem; the process allocator layer
with the Mesa DSOs routed ("Process allocator layer", "DSO side") removes the single SDK heap lock, and guest Zink on Venus would remove vrend.

Host proof (`conformance/drawgrowth.py --mode keep`: each frame links one new game-sized program and keeps it; census live heap per program, `--draws 1`):
R45b-equivalent vrend 992,802 B/program, RSS +271 MiB for 300 programs; with 0064 324,630 B/program, RSS +97 MiB, same time (14.4 vs 17.0 s);
mutant m1 (compiled objects never retired) 992,885 B/program -> `--max-live-per-draw 400000` FAILS, fixed PASSES.  Shader-reuse load `--mode hl`
(fixed-function, many combinations from shared shaders): 2.26 s vs 2.30 s (an immediate release without the compiled LRU cost 5.23 s: it recompiled shared
shaders for every new combination); `--mode wr` 90.0 vs 92.8 s (0064), `--mode var` 21.3 vs 21.0 s (measured with the immediate-release variant), same live/xfree
per draw, same gpud.log error counts.

## vtest wire audit against upstream virglrenderer 1.2.0 (2026-11-25)

Reference: the pinned `build/host/sources/virglrenderer-1.2.0/vtest/vtest_renderer.c` (U:line) against `gpu-server/vtest/vtest.c` (G:line, as of
this section). Clients: the LKL core (`~/lkl-kernel/core/dev/dev_gpu_vtest.c`, the only client on the console: virgl contexts, Venus contexts, one
sync per ring, SYNC_WAIT always infinite with one point) and Mesa's vtest renderer (host harness: Venus over vtest, finite and zero-timeout waits,
syncs per VkFence/VkSemaphore). Differential test: `tests/vtest-diff.py GPUD UPSTREAM_BUILD` runs the same sequences against gpud and the upstream
`virgl_test_server --venus --no-virgl --multi-clients` (lavapipe behind vkr) and compares what a client observes. The upstream server had refused
our Venus clients earlier only because it could not start its render server (`RENDER_SERVER_EXEC_PATH` unset), not because of the protocol.

| command | upstream | gpud | verdict |
|---|---|---|---|
| CREATE_RENDERER | U744: name of `len` bytes, context created | G4412: name `n` bytes, NUL-terminated, once | MATCH |
| PING_PROTOCOL_VERSION | U868: empty reply | G4422 | MATCH (diff) |
| PROTOCOL_VERSION | U884: replies min(client, 4); 1 -> 0 | G4437: only 4, else disconnect | DIVERGES-BENIGN: both clients send 4 |
| GET_PARAM | U938: MAX_TIMELINE_COUNT -> [1, 64]; unknown [0, 0]; allowed before PROTOCOL_VERSION | G4444: same values; gpud params (import, submit status, attach runs, scanout, dmem); needs PROTOCOL_VERSION first | MATCH (diff) / BENIGN ordering |
| GET_CAPSET | U1022: [0] unsupported or version > max | G4485: Venus only for (4, 0), virgl 1/2 v0 | MATCH (diff) |
| CONTEXT_INIT | U1071: same capset again = no-op, other = error | G4521: was "any second init disconnects" | FIXED (DIVERGES-BUG, no client hit it): same capset is a no-op |
| RESOURCE_CREATE_BLOB | U1349: [res_id] + fd; error -> client dropped | G4586: [id] + fd (+ dmem record when negotiated); a refusal is [0, errno] on a live connection | DIVERGES-BENIGN (dialect): the core relies on it; Mesa's client aborts on it as it dies on upstream's drop |
| RESOURCE_UNREF | U1450: unknown handle ignored | G4864: unknown handle disconnects | DIVERGES-BENIGN: neither client unrefs an unknown id (fail-loud) |
| TRANSFER_GET/PUT, SUBMIT_CMD, BUSY_WAIT (virgl) | U1469/1703/1789 | G4779/4784/4423 + ATTACH_RUNS/TRANSFER_LAYOUT/GLOBAL (gpud dialect for the core) | not differential-tested: covered by GLES2/3/31 CTS through gpud ("Conformance status") |
| SYNC_CREATE | U1978: objects recycled (U291 free list), unbounded | G4884: was ids 1..4095 never reused, then disconnect | FIXED (DIVERGES-BUG, Mesa clients): released ids no pending submit or wait still names are reused |
| SYNC_UNREF / READ / WRITE | U2012/2031/2076: unknown id -> error; WRITE may lower a value, wakes only on reaching | G4897 | MATCH (diff: sync-values, lowered-then-reached, read-after-unref) |
| SYNC_WAIT | U2152: readable only when ready; a wait already reached is written BEFORE the reply (U2205); expiry frees the waiter without writing | G4910 + G2130 check_waits | two DIVERGES-BUGs, both FIXED: timed-out waits were written ("signalled", above); an already-reached wait was written only after the fd was sent, so a guest polling at once saw VK_TIMEOUT (diff ready-at-receipt: 134 of 2000 late; dEQP timeline_semaphore.wait_for_* failed 2-3 of 4). Now MATCH (diff: 12 wait cases) |
| SUBMIT_CMD2 | U2412: batches without RING_IDX signal at once; MERGEABLE ring fences; timeline signals every earlier submit | G4344 submit(): RING_IDX required; non-mergeable fences, each retired (G2205) | DIVERGES-BENIGN: both clients always set RING_IDX; non-mergeable retires each fence (more callbacks, same order) |
| fence retire | U1907/1957: value set exactly (may lower) | G2205: value = max | DIVERGES-BENIGN: a ring point never lowers a sync for either client |

Concurrency: retire() runs on vkr's queue (sync) thread, called by `core/gpud.c` retire() after it dropped its callback lock (the core lock is not
held), and takes only the connection mutex; command handlers never call into the core while holding the connection mutex (submit() drops it
before gpud_core_fence), so no lock cycle exists between them. A SYNC_WAIT reply
is written under the connection mutex (the fd must be sent before a retire can close it); a client that stops reading its socket can therefore hold up
retires for its own connection, never another's.
Host proof of the fixes (2026-11-25): `tests/vtest-diff.py` PASS on the fixed build (all scenarios MATCH except the documented blob dialect);
mutants "reuse ignores references" (named-sync-not-reused DIFF), "never reuse" (sync-churn DIFF), "second init disconnects" (context-init-twice DIFF)
each FAIL; the build before the readiness fix fails ready-at-receipt; the pre-fix build fails context-init-twice, sync-waits and sync-churn.
The LKL core is not exposed to either SYNC_WAIT bug: its waits are infinite and it watches the doorbell fd with kqueue, so a byte written just
after the fd arrived still wakes it.
dEQP-VK through Venus vs lavapipe directly (same host, `conformance/run.py`, `api` + `synchronization` + `memory` complete, `pipeline` every 20th
case: 397,357 cases each, lists in `build/shader-freeze/deqp/`): Venus Pass 136,515 / NotSupported 260,816; direct Pass 152,252 / NotSupported
244,943 / Fail 148. Every case that passes directly and not through Venus was rerun on the build with all fixes and investigated:
- timeline_semaphore.wait_for_*, timeline_semaphore.wait.{all,one}_signal_from_{device,host} (6): the ready-at-receipt bug above; pass after it.
- internally_synchronized_objects.pipeline_cache_graphics, descriptor_pool.repeated_*_long: 60 s runner timeouts under load; pass alone.
- memory.allocation.basic.percent_1.*.count_12, copy_and_blit use_after_copy 1024x1024x2 msaa (6, ResourceError OUT_OF_HOST_MEMORY): gpud's
  per-context host quota (512 MiB, `quota rejected ... limit=536870912`) while the heap reported is the host's; a policy, not the wire.
- api.object_management.max_concurrent.instance (Crash): 32 instances need more than `MAX_CLIENTS` (64) connections; the client aborts on the
  refused connect. A capacity limit; the core opens one connection per guest Venus/virgl context, so the same limit bounds the guest.
- 17,255 NotSupported-through-Venus/Pass-direct: extensions Venus does not carry (VK_EXT_shader_object 10,122, external_semaphore_fd 2,858 (no fd
  export by design), copy_memory_indirect, device_address_commands, maintenance8, ...). The device extension list through gpud equals the one
  through upstream `virgl_test_server` except VK_EXT_image_drm_format_modifier (gpud only; dEQP-VK.drm_format_modifiers: 210 Pass through gpud).

## Venus head-progress telemetry

The ring consumer copies a snapshot of `[cur, tail)` once, then publishes head
after each **top-level** command. An indirect stream is nested inside its parent
command; its individual operations do not publish head. The telemetry does not
change these boundaries or any ordering, scheduling, or affinity policy.

`gpud venus sched` records the current native pthread policy, priority, TID
and low 64 affinity bits for vtest, the renderer context worker (which handles
notify/blob requests), and each ring consumer. A nonzero `*_rc` means the
corresponding value is not valid. On PS5, this is a native affinity mask; it
does not establish eligibility through Sony's additional CPU-mode gate.

`gpud venus ring`, `busy`, `ops`, `slow`, and `stage` report per-ring windows,
normally about 15 s while active (also at teardown). Span fields are
`count/total_us/max_us`. `first_head` and `last_head` measure from the
batch read to the corresponding publication. `poll_upper` bounds pickup from
the last observed empty tail, `notify_pickup` measures a matched native
idle-wake signal to pickup, and `unanchored` counts the rest. The host cannot
observe the guest's exact tail-store timestamp. Command opcode numbers match
`VkCommandTypeEXT` in the pinned protocol; the `slow` records give the eight
longest operations at each nesting level, with native monotonic time and the
starting head and batch bytes. Do not add nested durations to the inclusive
top-level totals. Likewise, a mutex/Vulkan/IO span is elapsed, not proof that
the thread slept for the entire span. `busy` compares elapsed and thread CPU
time on near-full batches and a 1/64 control sample; `cpu_us=-1` means the
thread clock was unavailable. A CPU-time deficit alone cannot distinguish
runqueue delay from uninstrumented native waits.

`gpud venus blob` separates native gpud core lock, preparation, render-socket
send/receive, and registration costs from the renderer worker's creation and
FD reply. Renderer stages include context-lock acquisition, SHM, mapping and
native memory export. Renderer time overlaps the core's receive, not a second
cost to add. These timings cover host processing, not the guest's ioctl.

Release defaults aggregate batches without timing each opcode, lock or
object lookup. The opt-in `venus_profile` PC field is independent of
sampled per-op timing and lane mode. A PC run logs `gpud venus pc export`
once for each discoverable diagnostic symbol with its loaded module
offset. PS5 `libkernel` leaf bins include caller frame return addresses
and a separate `stack_top_candidate` for frameless leaves; the latter
is not an unwind. A loader symbol name does not establish the extent of
unexported routines between two exports.

The PC-only PS5 startup calibration samples a known busy loop with no
native calls, then a separate uncontended mutex loop. It names native
caller frames where `dladdr` has a runtime symbol. A repeated exact
getcontext stack observed in the call-free loop is counted separately
as `signal_artifacts`; a mutex-only hit or any unrelated getcontext
stack remains in the profile. Calibration only runs with PC sampling.

## Venus typed object decode

Each table slot stores the guest ID, wrapper, native handle, and object
type in one 32-byte entry. A valid typed lookup need not load the
wrapper just to check the type. Each published wrapper records its slot
index; back-shift deletion and growth update the index under the same
object mutex. A native handle snapshot is used only for serial ring
descriptor payloads, whose underlying handles are fixed before
publication. Generic streams and decoder lanes still decode wrappers.

Descriptor updates and the hot bind commands hold the object mutex
only during argument decode, instead of reacquiring it per handle.
No driver call, lane dispatch, or ring-head publication happens under
that mutex. Serial descriptor updates and descriptor-set binds
decode native handles into the arena arrays and avoid the wrapper
translation pass. Typed lookups check the primary slot key once
and return on a match, without a secondary cache or its lifetime
traffic. Either bind form can prefetch a checked adjacent set ID;
neither prefetches across unknown wire-command boundaries.

A descriptor pool owns a contiguous active wrapper vector and a
bounded recycle suffix. Successful reset removes IDs under the
object mutex using the maintained reverse slot; reuse and frees
occur outside that mutex. Successful explicit free swap-removes
the active entries and repairs the moved indices; native failure
leaves the pool and published IDs intact. Publication remains
transactional, and does not expose partially allocated IDs.

## Frontend ledger lines (`fe:`, every 15 s from the gpud watchdog)

`gpud_fe_tick` in vtest.c, on the existing 1 s watchdog thread. Nothing blocks: the client registry, each client mutex, the Venus registry and
each context's fence lock are only try-locked (`busy=` counts what was skipped); counters are relaxed atomics.

```
fe: fences venus=<live>/<oldest_ms>@<ctx> venus_pend=<n>/<oldest_ms> virgl=<n>/<oldest_ms> waits=<n> expired=<n> lost_ctx=<n> enq=<n> busy=<n>
fe: vtest live=<n> ph=<poll>/<recv>/<command>/<teardown> max_cmd_age_ms=<ms> cmd=<n> ctx=<n> phase=<n> acc=<n> rej=<n> cls=<n>
fe: venus ring_max_cmd_bytes=<n> near_full=<n> ring_batches=<n> blob_infl=<n> res_live=<n>
```

`venus=` is the render-server ledger (`gpud_core_fe_stats`, gpud.c): fences queued for a context and not yet retired, and the age of the oldest
one. `venus_pend`/`virgl` are vtest's own pending lists (guest sync points, vrend fences). `ring_*` totals are folded in when a ring window
flushes, so they lag by up to 15 s. The same tick calls `ps5wl_gpud_log_threads` (thread census by entry function; per-entry lines only when
a thread started or ended, or every 8th call) and `ps5wl_gpud_log_kernel_threads` (threads by name and wait channel).

The compositor side has two producers for the beacon: `ps5_backend_flip_line()` (backend.c, also printed with the 15 s `profile frame` window and
on every `frame-stall videoout`) and `ps5_zc_scanout_line()` (zc_scanout.c, its tail):

```
fe: flip n/fail/us_max=<submits>/<fail>/<slowest us> pend/age_ms=<0|1>/<ms> eq_to=<n> lat_us_avg/max=<us>/<us> zc live/created/destroyed/fail/graveyard=<a>/<b>/<c>/<d>/<e> unmap_fail=<n>
```

The PulseAudio sink prints `fe: audio grains=… late=… dry=… max_gap_us=… max_render_us=… max_out_us=… err=… opens=…` every 60 s of playing audio, and
`fe: audio queue dry gap_us=…` (first 20) when the 3-grain hardware queue ran dry.

`PS5WL_GPUD_PHASE_HIST` is on in the CI frontend workflow: about 6 `ph_record` calls and 7 clock reads per request, 0.06-0.3 us of
atomics on top of the clock reads (measured on the Linux build host, `tests/gpud-phase-hist.c` header, 1-4 threads on one histogram).
The compositor's `profile frame/scene/input-to-next-commit` histograms are compiled in without `-Dprofile` (one `ps5wl_profile_add` per flip).

## Host heap accounting and the large-block heap (2026-12-18)

Class-B stalls (a burst of ~15 `fossilize_replay` Venus contexts): the anonymous map gains ~197 regions of ~190 KiB (64 KiB..1 MiB) and ~36 MiB per new
context, the heap grows 2-4 MB/s per live context while it lives and is released when it is destroyed.  Not RADV device creation (host-model RADV: +0.2 MB per
instance+device, +0.0 for property/format queries), not the vkr decoder temp pool (gc'd per ring batch), not the object table (64 KiB directory per context),
not the disk-cache backlog (16 MiB cap, 0 queued), not pipelines (23 KB each retained).  Host-model RADV measured with real SPIR-V: a `VkShaderModule`
keeps 1.001x its SPIR-V (`vk_common_CreateShaderModule`) until it is destroyed, and Fossilize keeps modules for the whole replay.

- Heap accounting (`common/census`, `ps5wl_heap_account.c`): live bytes by thread, owner (Venus/virgl context id) and module (RADV, Zink/GL, EGL, gpud);
  pf `HEAP_*` records 0x140b-0x1412 from the hcpu sampler, `fe: heap` every 5 s, `heap:`/`heap-owner:`/`heap-module:`/`heap-thread:`/`heap-site:` with the
  15 s memory sample, `heap-stall` at gpud and main-loop stalls.  pfview: "host heap" group.  Census on by default (`-Dalloc_census`);
  `PS5WL_HEAP_ACCOUNTING=0` builds Mesa without the DSO wrappers.
- Large-block heap (`common/bigheap`): blocks >= 64 KiB (<= 32 MiB, alignment <= 16 KiB) of the executable and, through `ps5wl_malloc & co.` (dynamic
  exports, weak in `deps/mesa/ps5_alloc_dso_wrap.c`), of the Mesa DSOs come from 32 MiB chunks of direct memory (type 12, prot 0x33, the thread-stack
  mapping), the pool that has ~2.7 GB free, instead of the SDK allocator's domain-0 / flexible memory.  Everything else, and every request it declines
  (cap `PS5WL_BIGHEAP_MIB` default 1536, `PS5WL_BIGHEAP_RESERVE_MIB` default 1024 of direct memory left to the GPU/guest/stacks, headroom or backend refusal,
  another thread growing), stays on the SDK allocator; free/realloc/usable_size route by address.  A fully free chunk is returned while the other chunks hold
  half a chunk free; the last chunk stays.  `heap-big:` line with the memory sample (chunks, mapped, live, peak, fallbacks by reason).  Host test
  `common/bigheap/test/bigheap.c` (gcc -O2, ASan/UBSan, clang): first fit and coalescing, cap, release, headroom back-off, router semantics (calloc, realloc
  across the threshold, realloc(p,0), aligned entry points), 8-thread stress, ~150-200 ns per big malloc+free pair.  CPU cache attributes of type-12 memory:
  write-back through a process mapping (`lkl-freebsd` `core/target/ps5/ps5_ram.c`: the donor's view of type-12 pages is write-back while the kernel DMAP alias of the same
  pages is UC; the thread stacks have always been type 12), and measured on the SotTR pf134 run: the Venus ring worker copies batches out of the ring (guest RAM, type 12)
  at 8.8 GB/s on average (up to 15 GB/s) and RADV writes its submissions into type-12 buffers at 7 GB/s; uncached or write-combined reads would be 0.1-0.5 GB/s.
  Console proof still open: direct-memory map cost, and whether any non-wrapped library frees a pointer it was handed.

## Lock scope in the thread pool and the ctx0 bind (2026-12-18)

Session 63 of the pf95b run: `virgl_lock` held by `virgl_proof_main` parked in `eglMakeCurrent -> _eglLockDisplay` (a futex wait on Mesa's display mutex) while
the host block workers slept in vmwait; the same shape applies to `pool_lock` of `gpud_threads.c`, which was held across `calloc`, the direct-memory
allocation + map and `pthread_create`.
- `ps5wl_thread_create`: `pool_lock` now guards only the lists and counters.  A free stack slot is popped (or permission to map one is counted in
  `slots_making`) under it; the record, the slot mapping, the attribute setup and `pthread_create` run unlocked; the record is listed under the lock (no
  blocking call inside) before the id is returned, so a joiner holding the id always finds it.  Frees (join, reaper) and the reaper's `pthread_create` are
  outside the lock too.  `tests/gpud-threads.c`: with a 300 ms slot make, adopt and the 15 s log complete in 0.01 ms (old code: 240 ms); 16 threads x 300
  create/exit/join/adopt cycles return every slot.  (Its adopted-slot check now waits for the reaper deterministically; it failed intermittently before.)
- The display mutex: `eglMakeCurrent` waits for it, so whoever holds it for long blocks every bind, and ctx0 is bound under `virgl_lock` (a lease in all of
  vrend, its own `force_ctx_0` calls included), so a bind parked on the mutex parks every lock waiter.  A probe-and-skip gate in front of the bind was tried and
  dropped (it hides who holds the mutex).  Mesa's `egl_relax` already releases the mutex around the driver call of most entry points; six were left holding
  it across the whole call: `eglCreateContext` (Zink creates a Vulkan device context), `eglDestroyContext` (Zink waits for the context's batches to retire),
  `eglDestroyImage`, and `MesaGLInteropEGLExportObject`/`FlushObjects` (flush and wait for the object).  Mesa patch 0109 relaxes them the way their siblings are:
  a context or image is unlinked before its destroy (no other thread can look it up; `eglDestroySurface` is the model), the share context and the interop
  context are held by a resource reference across the call, and the driver already runs a context's destruction unlocked when the last reference drops inside
  `eglMakeCurrent`.  The patch dry-run applies on the patched tree and the patched `eglapi.c` has no compile error beyond the missing Mesa build
  configuration (checked with clang in the build container); the console run is the proof.  Left as they are: `eglInitialize`/`eglTerminate` (once per
  display) and `eglReleaseThread` (takes `TerminateLock` for reading, not the display mutex).  With 0109 the unbind in `virgl_end` and vrend's context switches
  (`force_ctx_0`, `vrend_hw_switch_context`) take the display mutex only for the entry's bookkeeping (lookup, checks, the re-lock after the relaxed driver call),
  never across a driver call.  `virgl_end` and the two RAMMAP release paths now unbind only when the thread has an EGL context current
  (`virgl_unbind_current`: `eglGetCurrentContext` reads the thread's own state, no display lock), so a hold that never bound one (the closing client's 1 ms idle
  poll, registry and metadata sections) makes no `eglMakeCurrent` at all.  A hold that bound ctx0 must still unbind before it releases `virgl_lock` (EGL lets a
  context be current on one thread only, and every other ctx0 user binds it under the lock), and the driver's own bind/unbind work still runs under `virgl_lock`:
  that is the ctx0 lease and stays.  `SLOW_VREND_BIND`/`SLOW_VREND_UNBIND` slow-request stages and `ph_lock_hold` time it on the console.

## Host domain-0 exposures left after the large-block heap (2026-12-18)

- Mesa disk-cache write backlog: 0056 bounds each cache to 16 MiB of queued copies, but a Vulkan instance has two caches and gpud runs one RADV instance per Venus
  context, so 15 contexts could queue 15 x 2 x 16 MiB = 480 MB in the small VM domain when the disk is slow.  Mesa patch 0114 adds one bound for all caches of a
  library image (64 MiB, a compare-exchange counter that never exceeds it); a write past it is dropped and counted in `write_drops` exactly like one past its own
  cache's bound.  `deps/mesa/tests/disk-cache-backlog.sh` builds the host test around the real functions cut out of the patched `disk_cache.c`: 30 undrained caches
  hold 64 MiB (480 MiB before), 16 producers over 8 caches never push the counter over the cap and it returns to zero.
- Mesa's threads already have pooled direct-memory stacks: `u_thread_create` and every `util_queue` thread go through `thrd_create`, which patch 0023 sends to
  `ps5wl_thread_create` (2 MiB direct slots reused after the join); the console ledger shows `direct_slots=141 free=0 pooled_threads=141 fallback=0` during the
  burst (no default-stack fallback).  The only Mesa `pthread_create` calls left are the display-WSI wait/hotplug threads, which a headless gpud never starts.
- `PS5WL_BIGHEAP_MIN` (64 KiB) kept, cap raised from 1024 to 1536 MiB.  From the pf95b session data: in the session-62 burst (15 new contexts) the anonymous map
  grew +539 MiB in regions of 64-256 KiB and +114 MiB in 256 KiB-1 MiB, but only +31 MiB in regions of 16-64 KiB and +10 MiB in the >8 MiB regions that hold the
  small-block arenas (231 -> 241 MiB); malloc_stats inuse grew 233 -> 821 MB.  So at most ~10-40 MB of the ~590 MB burst growth is below 64 KiB: a 32 KiB
  threshold could move part of that, and pays up to 16 KiB of page rounding per block (17% on average for a block of 32-64 KiB, 33% at 48 KiB) plus a run-table
  scan per block; the data does not show a gain worth that.  The 233 MB baseline is small-block arena (the >8 MiB regions: 231 MiB at 185 s) and does not grow in
  bursts.  The 1024 MiB cap was at the measured demand (session 63: ~1.0 GB above the baseline) and HangLive's 09:05 death had 39 RADV devices (~2 GB at ~55 MB
  each), so the cap is 1536 MiB; the reserve, not the cap, bounds the heap against the GPU.  `heap-big:` `fb_cap` / `fb_headroom` / `fb_full` on the console say
  which limit binds; a request-size histogram below 64 KiB needs the census run (`heap-site:` / census size classes), which no existing run has.

## pf160 BL4 SIGSEGV in `aco::live_var_analysis`: audit (2026-12-18)

The instruction pointer read by ACO was 0x31c0aa2f0 with bit 31 of its low dword set (0x39c0aa2f0): 0x80000000 is UMUTEX_CONTESTED, the bit the kernel sets in a
umutex's `m_owner` (libthr `pthread_mutex_lock` on a held mutex) when a thread is about to sleep on it.  A one-bit set like that is what a thread that locks a mutex
whose memory has been freed and reused does to the new owner's data; a stale memcpy or GPU write would change more than one bit.  So the writer is a late locker of a
destroyed object, or a driver that mutates freed state, not an allocator handing one block out twice.
- `common/bigheap` audited line by line (boundary tags and merges, release hysteresis, `grow` and `take` under the lock, calloc zeroing, aligned/memalign/posix_memalign
  routing, realloc across the threshold, address-routed free/usable_size) and re-run under its 8-thread stress (gcc -O2, and TSan with ASLR off: no race): no path hands a block out twice, a
  clean run reports no poison hit or double free; the only code that writes into a user block is the router's `memset` (calloc) and `memcpy` (realloc), both of the
  block's own size.  What bigheap does change is reuse distance: a freed >= 64 KiB block is reused at once, where the SDK allocator kept it out of play longer, so a
  use-after-free that was harmless before lands in the next compile.  The quarantine (25e2ff3383) widens that distance and counts the writes.
- Mesa 0109 (this audit's finding about my own change): relaxing the display mutex around `eglCreateContext`/`eglDestroyContext` removed the only thing that kept
  the driver's context creation and destruction one at a time (upstream never runs two `eglDestroyContext` in the driver at once), and gpud closes Venus contexts in
  bursts (eight within 340 ms before the crash; each destroys a Zink context, a >= 64 KiB object full of mutexes).  0109 now takes a mutex of its own inside the
  relaxed region (`ps5wl_egl_context_driver_mtx`, around context create/destroy and the interop calls): the display mutex is still free for every other entry
  point while they wait, and they do not overlap each other.  Not proven to be the writer; it is the one change in that build that created a new concurrency in
  a path that frees such objects.

### pf167 SotTR SIGSEGV (crash 2), symbolized offline: the late locker is the ring monitor

Frontend pf167 (its `fatal_signal` is at +0x29d60, matching the boot's `fatal_handler`).  The faulting rip `0x205482e3b` is not in libgallium (base 0x203aec000, 22 MB);
libvulkan loaded at 0x204ea8000 (the base where all six return addresses of the chain follow a call instruction), so rip = libvulkan+0x5dae3b =
`aco::insert_waitcnt+0x1d1b`, called from `aco_postprocess_shader`, `aco_compile_shader`, `radv_shader_nir_to_asm`, `radv_graphics_shaders_compile`,
`radv_graphics_pipeline_compile`, `radv_CreateGraphicsPipelines` (RADV in a Venus ring thread, not Zink).  The instruction is `mov %rcx,0x10(%rdx)` in an inlined
red-black-tree rebalance (a `std::map` of ACO's wait contexts); the fault address 0x18e86 is rdx+0x10, so a node's child pointer held `0x18e76` = 102006, which is a
kernel thread id (the log's tids at that time are 101919..102434): the word was a umutex `m_owner` written by `pthread_mutex_lock` of the thread with tid 102006
on a heap block (the freed libthr mutex of a destroyed ring_mutex) that the allocator had already given to ACO as a tree node.  pf160's value (bit 31 set on a
nonzero word) is the same writer meeting a nonzero word: the kernel marks the umutex contested.  [INFERENCE, not read from the log: no log line names tid 102006] Tid 102006 is the ring monitor thread of Venus context 34 (the
ring thread of ctx 34 is 102007, the next tid, and a context creates its monitor right before its ring thread); the crash came 5 ms after `gpu ctx destroy id=34`.

The monitor wakes every period and locks `ctx->ring_mutex`; upstream's `vkr_context_destroy` destroyed that mutex and freed the rings before it stopped the monitor
(vkr 0159 reverses that, fceb72ae72; frontend pf171 and later have it, pf167 and pf160 do not).  The model `tests/vkr-teardown-order.c` shows the old order locking a
destroyed mutex in 298 of 300 teardowns under TSan (with a short period) and the new order clean.  Heap evidence from the same run: no `heap-big-uaf` poison hit or double free (the block
was a small SDK-heap block, not a bigheap block), so bigheap is not involved in this crash.

### Teardown audit of every Venus/gpud path with a thread and a mutex (2026-12-18)

Method: every `mtx_destroy`/`pthread_mutex_destroy`/`cnd_destroy` in the patched virglrenderer (src/venus, server, vrend) and gpud (core, vtest) read against the threads
that lock it; the real host tests run under ThreadSanitizer (gpu-server built with `-Db_sanitize=thread`, run with `setarch -R`; `tests/tsan-c11-shim.c` LD_PRELOADed:
glibc's `thrd_create`/`mtx_*` are not intercepted by TSan).  Clean under TSan: venus-lanes, venus-render-workers (real render workers creating and destroying
contexts, joining the workers), render-worker-progress, venus-object-table, venus-descriptor-pool, venus-streams (ring, stream workers and lanes through create, stop
and fatal; its only reports are the test's own global `calln`, read before the ring is joined when the run has no workers).
- Proved destroy-before-stop, fixed: the ring monitor (0159), and the submit gate `alias_mutex`, destroyed before the ring threads that lock it on every native queue
  submit (0162: the trylock loop of `vkr_context_alias_writer_enter` can never succeed on a destroyed mutex, so `vkr_ring_stop` would wait for it forever; `tests/vkr-teardown-order.c gate-old|gate-new`).
- Latent crash, fixed (0163): a context that `vkr_context_destroy` retains after the 5 s alias wait keeps its queue threads while its `render_context` is freed; the next
  fence retire dereferenced NULL (never observed in the collector log, which has no "retaining pinned context" line).
- Read and found in order: queue sync threads (`vkr_queue_sync_thread_fini` joins before the mutex and condition are destroyed; the device frees `free_sync_mutex` after
  its queues), vkr_device (`object_mutex` after the objects, 0159), lanes and stream workers (joined by the ring thread before their queue and mutex are destroyed),
  ring decoders (`resource_mutex` destroyed with the ring under ring_mutex), `wait_ring` (ring threads joined first), the per-context gpud fence thread and context
  record (unlinked, callbacks cleared, pins drained, thread joined, render context removed, then freed), `pool_lock`, and the 0113/0115 feeder (it touches the singleton
  queue, its own job and ring words only: no per-device object, so a device destroy leaves it nothing to lock).

### The real-code teardown test (`tests/venus-context-teardown.c`)

12 (or 8, or 15) threads each build a real `vkr_context` (the pinned libvulkan loader is dlopened; no instance), import a shared-memory resource for the ring, create a ring as
`vkCreateRingMESA` does, start a ring monitor with a 5 us period and the ring thread (which starts the stream workers), write 300 empty `vkQueueBindSparse` commands (each takes the
submit gate on the ring thread) on a fake device and queue, meet at a barrier with the commands still queued and call `vkr_context_destroy` together, 30 to 40 rounds.  The PS5
variant of the renderer is built for the Linux host for it (`-DPS5WL_PS5=1`, `-DPS5WL_HOST_PS5_VKR=1`, `tests/host-ps5-stubs`: the submit gate and the rest of the
PS5WL_PS5 code of the vkr sources are not in the plain host build).  Results on kvmhost: clean under ThreadSanitizer (with `tests/tsan-c11-shim.c`), under ASan/UBSan and plain, at
8, 12 and 15.  With 0159 and 0162 reverted the same test fails at once: 228 locks and 228 unlocks of destroyed mutexes, races on the ring list, a destroy of a locked mutex, and
`assert(ring == __next && "use _safe iterator")` in the monitor thread walking freed rings (the pf160/pf167 writer, in the real code).  The run also found one race in gpud's own
code, now fixed: `place_size` in `venus_place.c` was written unsynchronized by every ring thread's first `venus_place_get` (same value; now atomic).
Exit 77 (skipped) when libvulkan cannot be loaded.

### "Destroyed contexts keep their heap" was an artifact; the host heap growth of a Steam start is live guest GL contexts (2026-12-18)

The pf167 run's `heap-owner` rows showed 84 MB under ids of Venus contexts that gpud logged as destroyed (ctx 15: 18.3 MB 3.8 s after a 62 ms life; ctx 2: 12.9 MB, 40 s).
Two readings of the ledger were wrong.  (1) An owner id came from `c->virgl_ctx ? c->virgl_ctx : c->ctx`: the guest's virgl context ids and gpud's Venus core ids are two counters, so
"ctx=15" was mostly guest GL context 15, live (the slot already carried owner 15 at 1160758 ms, 42 s before Venus context 15 was created).  Virgl owners are now
`100000 + id`.  (2) A slot is one `pthread_self()` value: libthr reuses a thread structure, and the slot keeps its counters, so a slot's `live` is the outstanding bytes of every
thread that ever ran on it.
What grew the heap (58.9 MB to 244 MB between 1130 and 1206 s) is the sites that scale with the live guest GL contexts (the guest's `gpu ctx` live count went from 1 to 34, Steam
starting its helpers): `st_create_context` 41.7 MB in 49 blocks (0.85 MB each), RADV command streams 27.7 MB and command buffers 6.3 MB in 344 blocks (7 per Zink context: 49 x 7),
`zink_context_create` 5.3 MB (49), `create_batch_state` 3.8 MB (63): 85 MB, about 1.7 MB per guest GL context.  The 344 command buffers stay while no Venus context is alive
(they are Zink's, not a Venus device's), and the heap is flat once the context count is.  The thread-by-entry census shows 11 constant long-lived `thread_routine` threads and no
thread outliving its context.  No per-context leak is established; a real-code teardown test with a Vulkan instance would need the guest wire for vkCreateInstance and the device children.

### Full-lifecycle test on a real Vulkan driver, and the ledger slot fix (2026-12-18)

`tests/venus-context-lifecycle.c` (meson option `-Dvenus_driver_dir=<a Mesa source tree>`; `tests/venus-wire.c` encodes the guest's stream with the Venus driver's own generated encoders from
that tree, over `tests/venus-driver-shim`) runs real Venus contexts on lavapipe (`VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json`): vkCreateInstance, vkEnumeratePhysicalDevices,
vkCreateDevice with a queue (vkGetDeviceQueue2 with a timeline ring index), a command pool and two command buffers, a buffer with memory bound, a descriptor set layout, pool and
updated set, a shader module, a pipeline layout and compute pipeline, a fence, a recorded dispatch, a vkQueueSubmit and vkWaitForFences (the renderer refuses vkDeviceWaitIdle and
vkQueueWaitIdle); half of the contexts then destroy everything, the other half leave every object to `vkr_context_destroy` (the killed guest process); 8 contexts in a burst, destroyed
at one barrier.  LeakSanitizer (ASan build): no leak report.  ThreadSanitizer (c11 shim): clean.  Resident set over the later rounds, plain build: +1906 KiB per context over 6 rounds, +684
over 12, +165 over 24, +41 over 48, +14 over 96 (a warm-up that converges, not a per-context cost): no per-context leak in vkr or our patches on this driver.  RADV-PS5 itself cannot run on the host.
The ledger: a slot was one `pthread_self()` value for ever, so a new thread on a reused pthread structure inherited the old thread's counters and owner.  `ps5wl_census_thread_exit` (called when a
pooled or wrapped thread ends) now turns the slot into an orphan keyed `pthread_self()|1`: it keeps its owner, role and the bytes its blocks still hold (a `dead=1` heap-thread row: what a finished
thread left behind), the next thread on the structure claims a fresh slot and starts from zero, and an orphan whose blocks are freed is recycled (`tests/thread-slots.c` in common/census).

## What the guest asks of the pipeline path, and what identifies the host's caches to it (2026-12-19)

Venus exposure, read from the tree (virglrenderer 1.2.0 + our patches, `src/venus/vkr_common.c` allowlist) and the host RADV (`radv_physical_device.c`): `VK_EXT_graphics_pipeline_library`,
`VK_KHR_pipeline_library` and `VK_EXT_pipeline_creation_cache_control` (also core in 1.3) are in the allowlist and RADV offers them (GPL is on unless `RADV_DEBUG=nogpl`; nothing in our tree sets it), so
the guest sees them when its own Venus driver supports them (the guest's Mesa is the image's, not ours).  `VK_KHR_pipeline_binary`, `VK_EXT_shader_module_identifier` and
`VK_KHR_pipeline_executable_properties` are offered by the host RADV but are NOT in the allowlist because the Venus protocol (`venus-protocol/vn_protocol_renderer_*.h`, 1.2.0) has no encoder or decoder for them
(only the generic `vulkan_core.h` types): exposing them needs a newer venus-protocol on both sides, which the guest image would also have to speak.  The extension filter is the intersection of the host list and the allowlist
(`vkr_physical_device_init_extensions`), nothing of ours removes an extension.
The guest's Venus is Mesa 26.2.4 (Steam's own `gpu_topology` query in the collector log: `Virtio-GPU Venus (PlayStation 5 GPU (RADV NAVI21))`, `driver_id: k_EGpuDriverId_MesaVenus`, driver_version 26.2.4; llvmpipe LLVM 22.1.2 beside it).
Our pinned Mesa 26.2.0 (`src/virtio/vulkan/vn_physical_device.c`, `src/virtio/venus-protocol`) is the same series: its Venus driver supports `VK_EXT_graphics_pipeline_library` (on unless `VN_DEBUG=no_gpl`) and
`VK_EXT_pipeline_creation_cache_control`, and its venus-protocol has no pipeline-binary, shader-module-identifier or pipeline-executable-properties structures or commands, so the guest cannot encode them: the gap is upstream
Venus's, not ours, and there is nothing to update on the host until a Mesa release adds them to the protocol (the allowlist entry would then be one line plus the regenerated decoders).
Identity the guest keys its caches by (Steam's Fossilize replay for its pre-cache, vkd3d-proton's pipeline library, DXVK's state cache): vendorID / deviceID / driverVersion pass through from the host RADV (constants of
the Mesa version and the PS5 device); `pipelineCacheUUID` is RADV's `pdev->cache_uuid`, a hash of `-Dradv-build-id` alone (`radv_device_get_cache_uuid`), which the guest's Venus hashes into its own; the device UUID is
`ac_compute_device_uuid` over a fixed (invalid) PCI address, the same every boot.  So the guest's caches are valid exactly as long as the RADV cache id is, and nothing is per boot.  Before deps/mesa/cache_id.py ignored the
memory / balloon / counter winsys headers, every balloon patch changed the id: each such release invalidated the shader cache on the console AND the guest's own caches (Steam re-processes its Fossilize set, vkd3d-proton
discards its library), i.e. compiled the whole game twice.  Patch 0169 logs, per vkCreateDevice, the host identity (`pipelineCacheUUID=`), the enabled extensions and the GPL / cache-control feature state, and every 10 s the
pipeline counters (creates, libraries, links, FAIL_ON_PIPELINE_COMPILE_REQUIRED probes and COMPILE_REQUIRED answers, pipeline-cache creates with initial data classified accepted / wrong UUID / other device / bad header,
GetPipelineCacheData bytes) as `venus pipelines` / `venus pipeline-caches` lines.

## The slab was full after two minutes; large classes; where the compile CPU goes (2026-12-19)

BL4 load log (86 min, four sessions, 12,326 slow pipelines, 171,636 compile-ring PC samples): 72% of the samples are still the SDK allocator's mutex (`libkernel_sys+0xc761`), 98-100% in every load minute,
because the slab's 64 MiB cap was full (`spans_live=4096`) two minutes into each load: `fb_cap` 7.4M of 9.0M allocations at t=274 s, 19.8M against 19.0M slab allocations at t=395 s.  Ring windows of the same phase
(`gpud venus ring`, 16 KiB rings): in-batch 84-99% of wall, CPU 35-42% of wall, **11-13 thousand voluntary context switches a second per ring** (an outside-the-load ring: 100-600).
Fix 1: default cap 384 MiB, registry 65,536 slots (4b05889).  Fix 2 (this change): classes up to 56 KiB.

Size histogram (kvmhost, the real RADV/ACO of the host model compiling the benchmark's UE-style pair with `LD_PRELOAD` counting malloc/calloc/realloc/memalign; operator new ends in malloc):
91,000 allocations per pipeline (94 MB allocated); by usable size 97.9% up to 2 KiB, 98.4% up to 4 KiB, 98.8% up to 8 KiB, 99.0% up to 16 KiB, **99.6% up to 32 KiB (3,415 calls of the 32 KiB class = ACO's
chunk size, 111 MB: the largest in bytes)**, 99.8% up to 64 KiB, the last 0.2% above (bigheap).  12 threads for 10 s (197 pipelines): 340,687 calls between 2 KiB and 64 KiB, the sum of the per-class peaks of live bytes
in that range 168 MB, of which the 32 KiB class alone 12.6 MB live at peak.  So the small classes carry ~98% of the mutex traffic and the large ones ~2% of the calls but half the bytes, and the memory cost of covering
them is a few partly used spans: 19 large classes x 4 shards x 256 KiB = 19 MiB worst case, bounded by a quarter of the cap (96 MiB at 384 MiB).
The change (`ps5wl_slab.c`): 19 large classes (2.5, 3, 3.5, 4, 5, 6, 7, 8, 10, 12, 14, 16, 20, 24, 28, 32, 40, 48, 56 KiB), 256 KiB spans aligned to 256 KiB, large classes in shards 0-3, the registry stores every
16 KiB page of a span with the span's order in the entry's low bits (a pointer anywhere in a large span finds its span from the page it lies in; the span's base is the page rounded down to the span size).
`ps5wl_cxx_new` (the Mesa DSOs' operator new) follows the slab's range, so ACO's containers up to 56 KiB leave the SDK mutex too; a `delete` of a block above that still reaches the SDK's.
Host tests (`common/bigheap/test/slab.c`): every size 0..56 KiB, class edges, the quarter cap (`large-cap`), 12 threads x 150k operations with a quarter of the blocks large and a quarter of the frees by another
thread (`storm-large`), the registry churn and probe-cluster scenarios as before, the router and C++ forms; ASan/UBSan clean; mutants (register only a span's first page, ignore the order on lookup, release only the first
page, capacity without the header, no quarter cap) each fail a scenario.
What the console log did NOT give and the benchmark did: kvmhost (Ryzen 7 5700G, Zen 3, 8 cores / 16 threads) compiles one pipeline in 182 ms of CPU with one thread, 213 ms with 4, 363 ms with 8, 511 ms with 12
(throughput 5.5 / 18 / 21 / 21 pipelines a second): **per-compile CPU grows 2.8x with 12 threads on 8 cores because the SMT siblings and the shared L3 share the work**, with glibc's per-thread arenas and no mutex.
The console's 382 ms mean CPU per logged create, taken with 12-13 compile rings on 8 cores, is that curve, not an extra cost.  What the mutex costs is the other 55% of wall: the rings were 3.6 of 13 CPUs busy.
The attainable speed-up from removing the wait is bounded by the machine's compile throughput: about 2x on the console, not more; beyond it only less work helps (fewer variants compiled, a warm persistent cache).
New in the ring line: `user_us= sys_us= minflt= majflt=` (RUSAGE_THREAD deltas of the ring thread: where the CPU goes, and the page faults); CPU residency per core and CCX was already logged (`gpud venus cpus`), and the
`census: module` build ids (0af22f9) are in every build since that commit (the log read here predates it).

## The Venus compile rings sleep on the SDK allocator's mutex; a sharded small-object heap in front of it (2026-12-18)

What the always-on ring profile (`9de5d22f04`) showed.  Sampling every ring of the first Venus-profile sessions (`tools/venus-pc-readout.py --ring-class compile`): the 12-13 compile rings
(16 KiB, `vkCreateGraphicsPipelines` op 65 and `vkCreateComputePipelines` op 66) were not running during their batches.  In the 7.50-7.77 Ms BL4 shader-compile phase, 72% of
the 11,774 compile-ring samples (63% of op 65, 98% of op 66) are the signature `libkernel_sys+0xc761` (return chain `+0x3ef1a`, `+0x14e39`), which FreezeLive resolved from freeze stacks to
`pthread_mutex_lock`'s wait path under libSceLibcInternal `calloc` -> `sceLibcMspaceCalloc`: the SDK libc heap is one mspace behind one mutex.  A further 28% (all op 65) are in
`pthread_cond_wait` (`+0x67db`), which this change does not touch.  The same phase, per compile ring over 15 s windows: in-batch 38% of wall, CPU 22% of wall, 4,610 voluntary context
switches a second (3-5% in-batch and 370-630 csw/s outside the load); the `slow pipeline` lines of the phase: 2,096 creates, 1,306 s of wall for 739 s of CPU (57%), 299 s of it the
in-flight dedupe wait.  (The sampler records two frames, both inside libkernel for this signature, so the allocation sites above `calloc` are not in the samples; ACO and NIR/ralloc
allocate from every compile thread, which is what the contention itself says.)

The change (`common/bigheap/ps5wl_slab.{c,h}`, hooked first in `ps5wl_heap_route.c`, so the executable and, through the `ps5wl_*` exports, the Mesa DSOs get it):
- blocks of up to 2 KiB (24 classes, 16 B to 2 KiB, at most 25% apart, 16-byte aligned) come from 32 shards; a thread's shard is a hash of `pthread_self()` (no thread-local storage: the
  SDK's emulated TLS allocates on first touch); each shard has a spin lock (256 spins, then `sched_yield`) held for a few instructions and, per class, a list of spans with a free slot.
- a span is 16 KiB from `__real_memalign(16 KiB, 16 KiB)` (the only SDK call, one per 7-250 blocks, outside the shard lock), a 64-byte header and a bump index plus its own free list.  A
  free goes to the span's shard whichever thread frees; a span that becomes empty is given back unless it is the only span of its class in the shard.
- ownership is by address: the span's 16 KiB page is looked up in a registry (65536 slots since the cap rose to 384 MiB, linear probing, backward-shift deletion, entries written under a lock and read without one, a
  sequence counter makes a reader retry when a removal moved entries), so `free`, `realloc` and `malloc_usable_size` route as the large-block heap's do; a pointer of the SDK allocator or of
  the large-block heap is simply not a slab block.  `usable_size` becomes a lookup instead of an SDK call (the census calls it on every allocation).
- `PS5WL_SLAB_MIB` (default 384; it was 64 until the BL4 load log showed the layer full after two minutes and 88-100% of small allocations back on the SDK mutex) caps the span memory held at once; 0 turns the layer off; past the cap, or when the SDK refuses a span, the request goes down the old path.  The census
  report gains a `heap-slab:` line (allocs, frees, spans live/peak/new/released, fallbacks, double frees).
- Behaviour change to know about: small blocks are reused at once (LIFO per span), like the SDK allocator's; the large-block heap's quarantine does not cover them.  A pointer of ours handed
  to an SDK-internal function that frees or reallocs it (a `getline` buffer made by our `malloc`, say) is now a bad pointer for the SDK allocator at 16 B..2 KiB as it already was at
  64 KiB and up; callers that hand libc their own buffers to grow are the exposure (no `getline`, `getdelim`, `open_memstream` or `fmemopen` in the compositor, gpud or common code; the
  statically linked wlroots and the Mesa DSOs were not searched).

Host test `common/bigheap/test/slab.c` (kvmhost, glibc behind one mutex as the "SDK allocator"; gcc -O2, ASan/UBSan clean, clang -Wall -Wextra -Werror syntax clean): class sizes and waste
bounds, every size 0..2048, recycling and trimming, the byte cap, 12 threads x 300k mixed-size operations with a quarter of the frees made by another thread (stamp-verified, no
overlap, spans trimmed back to the one-per-class bound), registry churn with readers that must never miss a live block, the registry alone in its worst shape (a 300-entry probe cluster,
readers stalled mid-probe right after a key the writer is about to remove), the router (calloc of a recycled block, realloc across the class and the 2 KiB edge, alignment <= 16 versus
more, SDK pointers).  12 mutants killed (registry sequence retry, backward shift, free to the caller's shard instead of the span's, class off by one, release without unlinking, no cap,
full spans never re-listed, usable size off by one, calloc not zeroing a recycled block, realloc not copying, router free skipping the slab, spans never released).  The same router storm
(12 threads, 300k operations each) takes 1.4-1.6 s through a mutex-guarded glibc and 0.15 s with the slab in front (9-10x; a host's lock is cheaper than the console's, so this is a
floor on the contention, not a prediction); the SDK allocator is called 8,000 times of 2.4 million operations.  Console untested: the gain is to be read from the next sampled run
(compile-ring `libkernel_sys+0xc761` share, csw/s, in-batch fraction, `heap-slab:` line; before-figures above).

### The menu phase: one thread compiling, 65% of its samples on the SDK mutex (2026-12-19)

BL4 session of the 86-minute log (menu 4890-5130 s, 240 s; the earlier session's menu is 450 s): the main Venus ring (128 KiB) is 98% in-batch and 87% CPU while the 15 compile rings are
8% in-batch and 2% CPU; the ring's 20,328 PC samples are op 66 (`vkCreateComputePipelines`), 65% in the SDK allocator's mutex wait (`libkernel_sys+0xc761`) and 20% in the stage pool's condition wait.  So the
holder is not another compile ring.  What the log can say (that build, `heap-slab` cap 64 MiB, no pool): between 4913 s and 5096 s the layer made 42.8M allocations and **164,167 new spans and as many releases
(900 a second)**; every one is an SDK `memalign` and `free` (a VM call and page-ins inside the mutex), made by whichever thread's shard filled or emptied: the ring thread and its stage helpers, the only busy
threads.  `f015071` (the span pool) removes that; on the kvmhost model the same compile dropped from 10,838 new spans to 300.

What else still reached the SDK mutex on the compile path, found with the host harness (`/root/sizetrace/ph`, glibc as the SDK, 20 pipelines of the benchmark's SPIR-V): 1,925 allocations of 56-64 KiB and
their frees (the slab stopped at 56 KiB, the large-block heap starts at 64 KiB; the SDK served the gap, and a first touch or a trim of a block that size is a VM call inside the lock), and a `new` above the
slab's classes (`ps5wl_cxx_new` did not try the large-block heap).  Both are closed: the slab has a 20th class (64 KiB, 3 to a 256 KiB span, requests up to 65,535 bytes) and `ps5wl_cxx_new` falls
through to the large-block heap; the harness now reports 0 SDK calls and 0 SDK frees for the same run.  Not routed, by measurement: libc entry points that allocate inside libc (the SDK's own
internals cannot be wrapped from here): per 20 pipelines `strdup` 60 (start-up), `fopen` 8, `realpath` 4, `qsort` (no allocation in FreeBSD's) -- nothing per compile worth a wrapper; aligned requests above 16 bytes
under 64 KiB: 0 in the run.  LLVM is off in the PS5 Mesa build (`-Dllvm=disabled`), so there is no LLVM allocator to route.

To read the holder from the next log instead of inferring it: `heap-sdk-thread:` and `heap-sdk-site:` lines (six each, every 15 s) name the pthread (owner = Venus context, role = pf thread role of the census row)
and the call site (module+offset) that spent the most ticks in the SDK allocator, with calls, ticks, ticks over 100 us and the longest call (`ps5wl_route_who_*`).  A thread with few calls and a huge max
is the holder (a VM call under vmwait); many calls with small ticks each are the queue behind it.

### Where the 11.7 GiB direct pool goes while BL4 runs, and what was settled from code (2026-12-19)

Live log (4 GiB donation, BL4 in front), MiB: pool 11,712 (`direct_pool_bytes`, largest free run 4, sampled free 10-30); guest donation 4,096 (3,904 RAM + 96 page-table reserve + 96 unnamed); RADV BOs 7,037 = compositor
device (dev0) 128 + desktop Zink (dev1) 1,044 + BL4's Venus device (dev2) 5,865 (GPU-only 5,066 in 166 buffers, CPU-visible 469 in ~1,550, 32-bit window 330); of that ~120 is flexible spill; gpud bigheap 544
(17 x 32 MiB chunks, 541 live); pooled thread stacks 234 (117 slots x 2 MiB).  The sum is within 80 MiB of the pool, so there is no hidden consumer and no fragmentation: the pool is full and zero-sum between the
guest and the GPU.  Settled from code: (1) the 64 MiB buffers are not eager per device except the PS5 mesh/task emulation (`radv_device.c`: `ms_publish_ring` 16 MiB + `task_emu_bo` 69 MiB, created at device
creation when the device enables meshShader/taskShader; upstream allocates its task/mesh rings in the queue preamble when a shader needs them) and the GS-compute heaps (`radv_cmd_buffer.c`: 64 MiB, lazily at a command
buffer's first unbounded GS/tessellation draw, kept for the life of the command buffer, across resets).  Neither can be moved without changing `radv_device.c`, which is in the shader cache id (cache_id.py), i.e. a cold
first launch; patch 0134 therefore only counts: the by-device line has `id=` and `pri[app, query, descr+upload, shader+scratch]` (the creator's BO priority: GS heaps are descr+upload, task/mesh rings and shader arenas
shader+scratch) and every buffer of 16 MiB or more is logged (`radv/ps5: big bo dev= bytes= priority= flags=`), so the next log says which of them the 64 MiB pairs of dev0/dev1 are, before a cache-id bump is spent.  (2) Zink's
BO cache is upstream's (`pb_cache_init(500000 us, 1.5, 0, total_mem / 8)`, slabs 2^MIN_SLAB_ORDER..2^20); no patch of ours changes it, and the cache releases entries older than 0.5 s whenever a buffer is freed, so dev1's 1 GB
is live desktop surfaces, not a cache.  (3) The bigheap's 82 KiB x 1,789 blocks (and the 20 KiB x 1,789 beside them) are most likely `calloc` (their pc0 is not the one the 237/164 KiB `malloc` sites share, which fits the DSO wrapper's `__wrap_calloc`; inferred, the module table was missing): `radv_shader_binary_upload` keeps a calloc'd copy of every
shader's machine code (`shader->code`, 147 MB here), upstream does the same (it serialises it into the pipeline cache and `radv_shader_reupload` uses it), so it is not a deviation; on the console the arena is
CPU-readable and the copy could be dropped, but `radv_shader.c` and `radv_pipeline_cache.c` are hashed, so it waits for the next cache-id bump.  The 237/164/857 KiB `malloc` blocks (889/562/80 of them, 210/92/69 MB)
are not identified (candidates: retained SPIR-V of shader modules, serialized NIR of pipeline libraries); `heap-site:` lines now resolve a pc the census table does not know with `dladdr` (they came out `?+0x205...`),
so the next log names them.  (4) Thread stacks: the compile path measured on the host model with `ulimit -s` (UE-style 300 KiB shaders, the benchmark's): fails at 80 KiB, passes at 96 KiB, one thread or four; the
slot is now 1 MiB (10x the measured need, 117 MiB less direct memory; the SDK default is 2 MiB resident in full either way), slots are painted when made and the `gpud thread stacks:` line reports `used_max_kib` and
the number of slots past 256 / 512 KiB, so a smaller slot or a larger one is decided from the console's numbers.

**Mesa patch 0135 (the cache-id bump spent on both, 2026-12-19).**  Lazy mesh/task rings: `radv_device.c` no longer makes the 16 MiB mesh publish ring and the 69 MiB emulated task memory at device creation; the first
command buffer that records a draw needing them makes them (`radv_cmd_buffer.c`, one process-wide lock, an error on the command buffer if the 32-bit-window allocation fails), as upstream makes its rings when a shader
needs them.  No machine-code copy: `radv_shader_binary_upload` calloc'd `shader->code` for every shader; the serialiser (`radv_shader_code()`) now reads the arena's own bytes where the CPU can read the arena, and the copy
is kept only for invisible-VRAM uploads, replayable/replayed arenas (the re-upload to a new block), SQTT and fault detection.  Proof on the host model (the benchmark's pipelines through a VkPipelineCache,
`vkGetPipelineCacheData`): the data of 8 pipelines is byte-identical after its 32-byte header to the unpatched driver's, reloads with 8 cache hits, and the allocator harness counts 43 fewer allocations for 20 pipelines;
the mesh/task path has no host test (no mesh-shader workload on the model), it is reviewed against its four use sites.  The RADV cache id changes (5515613d... -> 24041650...): the next launch of each game compiles
its set once more, so ship this together with any other pending hashed Mesa change.  GS-compute heaps are not changed: `radv_cmd_buffer.c` is outside the cache id, so they are not part of this bump, and the next log's
`pri[...]` line says whether the 64 MiB pairs are GS heaps before a release policy for them is written (a heap per command buffer is kept across resets today).

### Audit: can a slab block reach an SDK or system routine that frees or reallocs it? (2026-12-18)

Which code allocates through the router: everything statically linked into the compositor (wlroots, libwayland, pixman, xkbcommon, libdrm, libffi, libepoxy, epoll-shim, PulseAudio with speexdsp and libsndfile,
zlib, virglrenderer, gpud; `deps/ps5/README.md`: every dependency is a static, position-independent library) through `--wrap` of the malloc family, and the Mesa DSOs (libvulkan, libgallium, libEGL and friends,
one meson build) through `ps5_alloc_dso_wrap.c`.  Not wrapped: libSceLibcInternal (Sony's libc heap, `strdup`, `asprintf`, `realpath`, `getcwd`, `setenv`, `putenv`, `setvbuf`, `reallocf`, the C++
runtime's operator new/delete), libkernel and the other SDK libraries.  A block of the SDK's is always safe (the router misses it by address and hands it to the SDK's `free`/`realloc`).  The only unsafe
direction is a block of ours that unwrapped code frees, reallocs or sizes.  Searched (sources of every library above, unpatched, plus our patches and code): `getline`, `getdelim`, `reallocarray`,
`reallocf`, `recallocarray`, `setvbuf`, `setbuffer`, `putenv`, `fopencookie`, `funopen`, `tdestroy`, `open_memstream`, `fmemopen`, `wordexp`, `hsearch`, `environ`, and every `sce*` call of the compositor,
gpud, common code, the shims and our Mesa patches.
- `getline`: wlroots `xcursor.c`, libffi `closures.c`, libdrm `amdgpu_asic_id.c`/`xf86drm.c` all start with `line = NULL`, so libc allocates (an SDK block) and the code frees it through the router: safe.
  `open_memstream` (Mesa `util/memstream.c`, wlroots `backend/drm/atomic.c`, libwayland `connection.c`, libdrm): libc allocates and grows its own buffer, the caller frees it: safe.
- `reallocarray` is Mesa's own inline (`util/reallocarray.h`, calls the wrapped `realloc`) and only llvmpipe calls it (not in the console's build); libc.a's `reallocarray.o` is a static member that links
  against the wrapped `realloc`.  `reallocf`: no caller.  `setvbuf(NULL)` only (Mesa hud).  `putenv` (PulseAudio `core-util.c`) keeps the pointer and never frees it: the leak is the API's.
- No `sce*` API the code calls takes ownership of a caller's heap block (`sceKernel*Memory`, `sceVideoOut*`, `scePad*`, `sceUserService*`, `sceSystemService*`, `sceAgc*`: handles and out-parameters
  only; `sceSystemServiceLoadExec` does not return).
- pthread-key destructors and `atexit` handlers that name `free` are references the `--wrap` rewrites (statically linked code) or the DSO link rewrites; blocks crossing between the executable and the Mesa DSOs
  use one router.  The lavapipe ICD (a separate build, `deps/mesa/lavapipe.py`) is the one DSO whose link is not wrapped; gpud loads `libvulkan.so.1`, which is RADV, and passes NULL Vulkan allocator callbacks, so no block of ours is freed by it.
- Found: the SDK's C++ allocation functions (`_Znwm` ... `_ZdlPv...`, 24 forms, all exported by libSceLibcInternal; libc++.a has none) are not malloc/free references, so ACO's containers and every other
  `new` of the Mesa DSOs bypassed the router and still slept on the SDK mutex.  Not a bad-free hazard (the pair was self-consistent) but the part of the compile traffic the slab did not reach.

The fix for that: `ps5_alloc_dso_wrap.c` wraps the 8 `new` and 14 `delete` forms the SDK exports (names in `deps/mesa/build.py`, so the DSO links carry `--wrap` for each).  A `new` of up to 2 KiB with alignment
<= 16 is `ps5wl_cxx_new` (the slab, exported by the compositor next to the other `ps5wl_*` entries); every other `new`, and any failure, is the SDK's own operator new (its bad_alloc / new_handler behaviour is
kept).  Every `delete` form first asks `ps5wl_free_owned` (slab or large-block heap, so a `malloc` block deleted by `delete` is freed correctly too) and otherwise calls the SDK's operator delete, which is what a
block of the SDK's operator new needs.  All delete forms are wrapped on purpose: a slab block must never reach an unwrapped one.  The census is not told about C++ blocks, as before.  Remaining exposure, same
kind as above: an object made by `new` in our code and destroyed by Sony-internal code (a `std::thread` state, say, if the shared libstdc++ were used; the console links libc++.a statically, so the C++ runtime
is inside the wrapped link).

Host test `common/bigheap/test/slab_cxx.cpp` (`run-slab-cxx.sh`, kvmhost; the wrap names are read from `build.py`; static libstdc++ like libc++.a; the SDK's operators emulated over glibc's unwrapped malloc in
`slab_cxx_sdk.cpp` so a slab block that reaches one unwrapped is a real bad free): all forms (sized, aligned, nothrow, array, zero size, bad_alloc kept), mixed `new`/`free`/`malloc`/`delete`, a block of the SDK's
(foreign) deleted through the wrapper, STL containers, and 12 threads x 200k new/delete with cross-thread deletes.  9 mutants killed (owned check removed, `new` never slab, alignment ignored, sized / array /
aligned deletes left unwrapped in `build.py`, nothrow new unwrapped, no SDK fallback in `new`, `ps5wl_free_owned` false).

### The other 28%: the graphics creates in `pthread_cond_wait` are Mesa 0068's in-flight dedupe wait (2026-12-18)

The compile-ring samples in `pthread_cond_wait` (`libkernel_sys+0x67db`, caller `libvulkan.so.1+0x3a940a`; 231 sample bins, all `op=65`, none `op=66`) are the wait of `radv_pipeline_inflight_begin` (patch 0068):
a thread that misses the cache for a pipeline hash another thread is compiling waits on `radv_inflight_cond`, then searches the cache again.  Evidence: only graphics creates wait (compute: 0 of 995 slow
creates, 0 samples); in the 7.50-7.77 Ms window the `slow pipeline` lines book 299 s of `wait_ms` against about 380 s of in-batch time implied by 28% of the compile-ring samples (2,096 creates, 1,306 s wall); over
the later 300 MB of log 210 of 2,580 slow graphics creates waited (8%), 105 s of 1,588 s, median wait 470 ms starting 524 ms into the owner's compile (p90 726/839 ms), always for a compile of 3 distinct owner
threads.  This is not lock contention: the waiter costs no CPU and waits exactly the owner's remaining compile, which is what a duplicate compile would cost in wall time (plus the CPU of a second compile on a
saturated console).  There is nothing to change in the wait; it shrinks as the owner's compile does, which is what the slab and the C++ `new` coverage are for (the mutex the owner sleeps on).  (The mapping of
`libvulkan+0x3a940a` to `radv_pipeline_inflight_begin` rests on the numbers above and the patch's structure; no libvulkan with symbols is available off the CI build.)

#### BL4 in game on pf184 (collector pf95b, compositor clock 8.35-8.94 Ms): what the ring, the guest and the cache say

Binaries: the run's manager log names frontend pf184 (launcher pf150), and only pf184's unstripped objects put the hot offsets in the right functions (pf189's did not).  Frames (`gpipe f`, one
per game frame): 16.7 ms apart while the menu runs, then 80-500 ms apart for most of the 9 minutes in game (2-10 fps, 19 at best); end-to-end latency per frame stays 1-5 ms, so the time is
before the frame is submitted, not in the flip.  The compositor's own flips stay at 55-60 a second throughout.

- **The main ring (ctx 45, 128 KiB) is busy, not saturated.**  In the heaviest windows it moves 0.97 GB and 7.3 M top-level commands per 15 s (65 MB/s, 480 k commands/s, 133 B each), `batch_wall`
  59-72 % of the window, thread CPU 66-89 % (the rest polling), 1.7 commands per batch on average, 1.2 us per command all-in.  A batch as large as the whole ring (131 k, 1100-1400 commands) happens,
  so bursts fill it; the average batch is two commands, so the consumer mostly waits for the guest.  `sampled_ops`: vkUpdateDescriptorSets (79) is 94 % of the timed time at 4.9 us a call, but those
  are the timed batches: each timed command pays two `venus_thread_cpu_ns` syscalls (15 % of the op-79 PC samples sit in them), so 4.9 us is the cost of being measured; the all-in figure above is the real one.
- **The PC samples of op 79** (pf184 symbols): `vkr_context_publish_ring_head` after the `xchg` that publishes the head 20 %, memcpy/memset in Sony's libc 24 %, the timing calls 15 %, object table
  lookups and `vn_decode_VkDescriptorSet_lookup` 10 %, the native `radv_UpdateDescriptorSets` 8 %.  The driver call is the smallest part; the rest is per-batch cost with batches of two commands.
- **Pipeline creation** is 74 % of all ring PC samples (compile rings of ctx 45) and almost all of it is waiting: 3428 samples in `mesa_db_lock` (the owned DB's `flock_mtx`) from
  `mesa_cache_db_read_entry`, 3079 in a write/read syscall under that lock, `mesa_db_write_times` every 256 hits.  1211 `radv/ps5 slow pipeline` lines (>= 250 ms; median 289 ms wall, 0 CPU, no
  compile, no wait) are cache hits queued behind one another; from 8.76 Ms real compiles follow (compile_ms 74 s in one 30 s window: the new build's cache id, every pipeline a miss).
- **The guest is memory starved** (mem=3904 MiB, `MemTotal` 3835 MiB for the whole window: the balloon did not move): MemAvailable 190-470 MiB, page cache 430-680 MiB, 1-5 k major faults and 2-10 k file refaults a second, 5-25 MiB/s
  of swap, PSI memory some 3-36 % (avg10), iowait 5-35 % of all CPUs.  Guest CPU is 5-12 % overall (about 1.5 cores): no guest thread is CPU-bound.
- **What follows**: the ring's per-command cost is worth cutting only where the game outruns it (the burst windows, 8.43-8.53 Ms, ~10 fps); the long gaps in windows with a quiet ring (8.55-8.76 Ms, 1-3 fps) are
  the game waiting for something the host does not show: pipelines (the cache lock), memory (refaults and swap), or the guest's own threads.  The descriptor volume (26-48 k updates a frame) is decided by
  the guest's vkd3d-proton and Venus encoder, stock userland: no update-template or push-descriptor path reaches the host as anything but vkUpdateDescriptorSets writes.
- **Fixes that followed** (frontend after pf184).  (1) Mesa patch 0129: a cache hit takes the owned DB's lock for the lookup only (pread and the access-time write-back outside it); see `deps/mesa/README.md`.
  (2) `venus_cost_begin/end` read the thread CPU clock (a syscall) only with `PS5WL_VENUS_COST_CPU=1`.  The `gpud venus descriptor` lines of the 8.43-8.94 Ms windows (444,638 sampled updates, ctx 45 main ring) gave
  `update` 2211 ns wall a call and `update_native` 126 ns, thread CPU 3432 and 1150 ns a call: the phase pair held four clock syscalls, so the native `radv_UpdateDescriptorSets` was about 6 % of the
  measured call and the measuring was most of the rest.  With the syscalls gone the same line reports the wrapper's own cost (decode, lookup, publish) and `cpu_count=0`; compare `update` against `update_native`
  in the next gameplay log before changing the op-79 decode or dispatch.  Host test: `gpu-server/tests/venus-cost-clock.c` (the thread-clock reads are counted by an interposed `clock_gettime`: none by
  default, one at each end with the switch; the unconditional read fails it).
- **Where the 2211 ns of `update` went (no fast path was built)** (vkr 0166, same log).  The clock syscalls are most of it.  `update_native` cost 1150 ns of thread CPU against 126 ns of wall, so one `clock_gettime(CLOCK_THREAD_CPUTIME_ID)`
  is about 1.0 us here; `update` holds two of them in its wall time (2 x 1.0 + 0.126 leaves about 40 ns for the wrapper: handle replacement and the prefetch loop) and three in its CPU time (3.43 us - 3 x 1.02 - 0.126 leaves
  about 230 ns).  The host model (OcclusionFix's cold-object bench, `/root/ocfix/bench`, every table slot, wrapper and ring line flushed from the caches, the 60 ns native replaced by a spin) puts the whole
  top-level update at 143 / 239 / 168 ns for its three kinds (1 UBO, UBO + 2 CIS, 4 sampled images), `update_total - update_native` at 31 ns, and a prefetch of the batch's ring lines no better than none.
  So a decode-and-dispatch fast path for vkd3d's pattern (0156's approach: slot handles, prefetch, batched runs) would be cutting about 0.1 us of a command that costs about 1 us on the console, and nothing in the 738
  PC samples the BL4 profile named `vkUpdateDescriptorSets` points at it: the radv call and its memcpy are a fifth, the table finds and `vn_decode_VkDescriptorSet_lookup` 6 %, the clock syscalls 143
  samples (19 %, gone with `PS5WL_VENUS_COST_CPU` off), and over a third (149 in the `xchg` of `vkr_context_publish_ring_head` via `venus_streams_publish`, 95 in the libc `memcpy` under `vkr_ring_thread` that copies the batch out of
  the guest's ring, 35 in a per-batch pf tick) are not the command at all: the slot that names the command was never cleared, so the ring thread's batch copy and head publication were credited to the command before
  (patch 0166, `VENUS_PC_OP_BETWEEN`, shown as `between commands` by `tools/venus-pc-readout.py`; host test `gpu-server/tests/venus-ring-pc-op.c` runs a real ring thread with the sampler on and fails without it).
  What is left is per batch, not per command: the ring averages 1.7 commands a batch (about 2.2 us a batch at 59-72 % busy), and each batch pulls the guest's tail line, copies its bytes, and publishes the head
  with a sequentially consistent store while the guest reads that head line on every submit (`vn_ring_has_space`, stock userland): two cache-line transfers between the cores per batch.
- **Lazy head publication (vkr 0167, on; `PS5WL_VENUS_LAZY_HEAD=0` turns it off) and in-place decode (vkr 0168, off; `PS5WL_VENUS_RING_INPLACE=1` turns it on).**  A batch that ends with nothing to show
  (no reply, no registered waiter, under a stride of 4096 bytes) leaves the head unpublished; it is shown at the next publication point (before a command that may block, after a reply, a stride, a waiter), when the
  ring thread has seen no new work for 2 us, before the ring's idle status bit, and on stop.  The guest sees at most a stride less free space; a `vn_ring_wait_all` ends up to 2 us later (0.3 -> 2.4 us p50).
  Measured with `tests/venus-ring-bench.c` (the real ring thread, stream workers on, the real descriptor handlers over a fake driver, fed by a producer that submits as `vn_ring_submit` does with the driver's own
  encoder; `tests/ring-bench/ab.py` runs the variants interleaved; build with `-Dvenus_driver_dir=<mesa tree>`), kvmhost Ryzen 7 5700G, guest and ring on two cores, medians of 5, native calls spun
  at 1800/70/60 ns: at 1.33 commands a batch the ring's busy time per command is 266 ns against 277 (-4 %; a 5900X: 267 against 278), the producer's stalls (count and time) unchanged, 1.7 ms once at start;
  saturated (300 commands a batch, ring 99 % busy) throughput 4.34 M against 4.37 M commands/s, stalls 81 k against 80 k: no change, as the head is then published a stride at a time either way.  Throughput does not
  rise because the guest, not the ring, is the slower side at 1.3 commands a batch: what falls is the ring's busy time (and the head line's transfers; `tests/venus-ring-head.c`: the guest sees 390 head values for
  20,000 paced commands against 17,628).  In-place decode: the ring's busy time +3 to +7 % without a prefetch, -2 to -1 % with one (noise), so it is opt-in: a console run of `PS5WL_VENUS_RING_INPLACE=1` is the
  only measurement that can say what the copy costs there.  The host cannot price the console's cross-core latency: the 20 % of op-79 samples in the head's `xchg` may be worth more there than the 4 % here.
  Read the next gameplay log's `between commands` share (0166) against this.
- **Lazy head with the stream workers on** (the first bench and head test did not set them; corrected): busy ns per command, base against lazy, medians of 5, native calls spun: 5900X 301 against 288 (-4 %) at 300 ns of guest work and
  357 against 336 (-6 %) at 1500 ns; kvmhost 294 against 275 (-6 %) and 332 against 309 (-7 %); stalls unchanged, `wait_all` p50 0.3 -> 2.4 us.  The 0167 figures above stand (-4 %) to a few points.

#### BL4 gameplay on pf205 (collector pf95b, compositor clock 4.109-5.312 Ms, 2026-12-19 00:32-00:52 UTC): 18.8 fps on average, and where the lost 824 s went

Source: `logs-9530.log` segment of the run (64 k lines), the 15 s windows of the compositor's `profile scene` (the game's surface commits; `profile frame` is the 58 Hz VideoOut re-flip and says nothing about the game), the main
ring (ctx 51, 128 KiB, `gpud venus ring`/`cpus`/`pc`/`sampled_ops`), the `slow pipeline` lines, `heap-slab`/`heap`, and the guest's `/proc` samples every 6 s.  Symbols from the pf203/pf205 `libvulkan.so.1` (the two resolve the hot
offsets to the same functions; the log has no build id).  [C] = read from this log, [I] = inference.

- **Frame rate** [C]: 22,579 commits in 1200 s = 18.8 fps; 80 windows of 15 s: median 9.8 fps, 25th percentile 2.1, 75th 36.7; 540 s under 5 fps, 240 s at 5-20, 225 s at 20-50, 195 s at 50-60.  Stretches at 60 fps exist (271-301 s,
  376-421 s, 541-556 s at 50-55): there the main ring is 7 % busy (11.7 k commands/s, 6 commands a batch, 0.9 MB/s) and nothing is waiting.  Lost frame time (60 fps minus the window's rate, 824 s of 1200) by what the guest and the
  compile lines show in the window: **compile only** (no swap: PSI memory some < 10, 10+ slow pipelines) 310 s (38 %, 28 windows); **neither** 263 s (32 %: the 797-1037 s block at 2.0 fps and 1127-1202 s); swap and compile 161 s
  (20 %); swap only 90 s (11 %).
- **The main ring is not the bottleneck at any point** [C].  At 665-790 s (about 12 fps) it takes 700 k commands/s (55 k a frame, 69 % of the timed op time vkUpdateDescriptorSets at 0.4 us each), 1.6 commands a batch, **41 % busy**
  by `batch_wall` (0.56 us a command in a batch), the thread 90 % on CPU (polling for the next batch), the guest at one vCPU (6.6 % of 13): the producer is the bound, as in the 12 fps burst of pf184.  `between commands` (0166) holds
  50 of 23,343 main-ring PC samples (0.2 %) over the run: the per-batch work (head `xchg`, copy) is not where time goes in this build; lazy head (0167) was not what BL4 needed.  The ring is slow only when a command blocks it (below).
- **The ring thread migrates on nearly every batch** [C].  `gpud venus cpus` at 700 s: each of the CPUs 0-12 ran 130 k-700 k batches in 15 s (CPU 6 700 k, CPU 0 141 k); at 273 s (60 fps) the same spread; the place lines of this
  build say `verdict=off`, `current=1fff`, ring first seen on CPU 2, workers on 0 and 4.  This is what the placement change (this commit, default on) keeps in one CCX.
- **The compile phases sleep on the SDK allocator's mutex** [C].  Signature `libkernel_sys+0xc761` (DESIGN, "compile rings sleep on the SDK allocator's mutex"): compile-ring samples 88-98 % in it in every window from 76 s to 782 s
  and 93-100 % at 1037-1127 s; the main ring 65-100 % in 571-782 s.  The `slow pipeline` lines (3,307): compute 2.6x and 3.5-4.3x (665-790 s) wall over CPU; `heap-slab` is pinned at 4,096 spans (the 64 MiB cap) from 90 s,
  71.6 M of 149 M allocations (48 %) went back to the SDK, 28.5 M of them in the 90 s from 636 s (317 k/s).  `4b05889` (cap 384 MiB) and `2b19062` (the `heap-sdk` line: calls and ticks inside the SDK allocator by size)
  answer this and are not in pf205.  **They do not explain the longest block**: from 726 s `fb_cap` is flat (the slab had room) and the main ring still sleeps in the heap mutex.
- **The 797-1037 s block (2.0 fps, the commit period a flat 500 ms)** [C].  The guest is idle (CPU 2-5 %, PSI 0, load 3, no swap), the main ring 100 % busy with 90 % thread CPU, 150-400 commands/s in batches of ~1000 behind
  one command that takes 4-10 s; every PC sample is in vkCreateComputePipelines (15,197): 61 % the heap mutex, 9 % `mesa_db_lock` from `mesa_cache_db_read_entry` (the DB's mutex, held by the writers: 0129 moved the reads out of
  it), the rest compile (nir_opt_algebraic, nir_opt_dead_write_vars, ...).  The sampled slow commands say cache-miss creates of 100-270 ms each, serialised on the ring that carries the render thread; compile rings are mostly idle
  (condition waits).  The game is waiting for the host.  **Who holds the heap mutex is not in the log**: the PC sampler records two frames and only ring threads, and the stall sampler fires at 3 s for a worker (once, below).
  [I] a holder outside the rings (a stage helper, the disk-cache writer, the census) that is slow in the allocator.  The `heap-sdk` line will say which sizes and how long.
- **One 17 s freeze of the compile side** [C]: at 623-640 s eleven creates finished together with 17.4 s of wall and 0.2 s of CPU each, and the main ring's samples of that window are 97 % `mesa_db_lock`: the DB's mutex was held
  for about 17 s.  [I] a compaction (the cache is 1 GiB and drops half when full: ~512 MiB read and rewritten through stdio under the lock, which at 60 MB/s is 17 s); the log has no DB size, so this is a guess to check.
- **Guest swap and disk** [C].  MemTotal 3,836 MiB from 61 s; swap used 1.1 GB at 135 s and 4.4-5.5 GB from 300 s; zswap held up to 2.4 GB in 785 MB.  In the 30 windows with PSI memory some >= 10 %: 2-10 k pages/s swapped,
  1-4 k major faults/s, allocstalls to 1.3 k/s, PSI io some 12-62 %; the guest's block host wait (`last-blk-hostwait`) 1.0-1.7 ms before 180 s and **17-44 ms a read and 5-15 ms a write** at 197-431 s (27-65 calls in ~125 ms:
  the disk saturated, O_DIRECT) while the guest's CPU stays at 2-10 % of 13: its game threads wait on I/O.  A reclaim storm at 524 s (allocstall 7,089/s, major faults 23.9 k/s).  At 1037-1127 s PSI memory some 24-53 %, the worst
  gap (20.2 s at 1082 s, then 8.4, 6.8, 4.6) and the stall sampler's one record (1072 s: a client worker 3.1 s in `context_send` from `gpud_core_submit`, the core not answering): the guest, not the host, froze.
- **Balloon and the feeder** [C].  The GPU balloon stood at 1024 MiB from 70 s (device-local 6.1 of 11.6 GB), the guest's MemTotal never moved, the log has no balloon-wait line: no balloon stall.  `near_full` is 0 at 60 fps and
  2-359 per window only while the ring is blocked in a create: ring-full is the symptom of those blocks.
- **Each gap of 3 s or more** (the max commit gap of a window): 16-46 s (3.3, 2.0, 2.7): the load's compiles (one VS took 8.1 s for 1.1 s of CPU) [I: the main ring's windows start at 167 s]; 151 s (3.7): swap (PSI 11.7, 1.1 k pages/s,
  1.1 k faults/s); 331, 361, 466, 511 s (3.7, 7.4, 4.1, 9.6): swap and reclaim (PSI 32-43 %, 3-8 k pages/s; 361 and 511 with 84 and 180 slow creates); 640 s (17 s of the compile side): the DB lock; 1052, 1082, 1097, 1112, 1127 s
  (8.4, 20.2, 4.1, 6.8, 4.6): the guest frozen by swap.  The 2 fps blocks: 571-662 s (compile, PSI 5-12 %), 797-1037 s (host: compute creates on the ring, no swap), 1127-1202 s (host: ring 98-100 % busy in creates, `mesa_db_lock`
  17-61 %, heap mutex 17-49 %).
- **What this run was** [I]: the first launch after the shader-key changes of 0102/0106/0112 and 0130 (the stage pool changes the cache id), so the compile counts (3.3 k slow creates) are a cold cache; a second run on the same id
  has them as hits (0.01 ms at the median in the SotTR pf160 session).  Run it again on the same build before judging the compile blocks.

### Guest memory by process, BL4 load and gameplay (collector pf95b, guest-procmem + meminfo, 2026-12-18)

Two guest-RAM configurations with the same game: mem=4837 MiB (6.6-7.9 Ms) and mem=3835 MiB (8.08-8.94 Ms); the balloon never inflated in either (`actual=0`).  MiB; "resident" = anon + shmem of the process
group, "swapped" = its VmSwap; one sample about every 100 s through the load (first 2-3 minutes) and the gameplay after it.

| 3835 MiB guest | boot desktop (8.08 Ms) | load (8.19 Ms) | gameplay (8.47-8.85 Ms) |
|---|---|---|---|
| BL4 process (comm `GameThread`/`Borderlands4.ex`, one pid) resident / swapped | 279 / 0 | 1587 / 1938 | 1250-1730 / 1940-3500 |
| Steam + steamwebhelper x3 resident / swapped | 967 / 0 | 326 / 483 | 170-320 / 450-630 |
| Wine helpers (xalia.exe, wineserver, ...) | 75 / 0 | 6 / 44 | 2-4 / 45-50 |
| desktop (plasmashell, kwin, Xwayland, kded, ...) | 180 / 0 | 12 / 171 | 8-12 / 170-180 |
| guest-wide: AnonPages / Cached / SwapCached / Shmem / Slab / Unevictable | 1602 / 1834 / 0 / 714 / 228 / 277 | 1769 / 661 / 650 / 322 / 279 / 283 | 1800-2100 / 470-660 / 740-1310 / 290-300 / 290-300 / 281-283 |
| MemAvailable, swap used | 1192, 0.1 GiB | 401, 4.0 GiB | 155-337, 4.7-6.2 GiB |

The 4837 MiB session is the same picture (the game 2.0-2.8 GiB resident + 1.3-2.9 GiB swapped, MemAvailable 200-600 MiB, swap 3-6 GiB).  Peak anon+swap of the one game process: 5.5-5.9 GiB in every session; the next
three processes are steamwebhelper (0.57 GiB), plasmashell (0.26) and a second steamwebhelper (0.23); fossilize_replay was 16 processes of ~6 MiB each in the early sessions and absent in these.  The game grows about
1.0 GiB in 20 minutes (4837 MiB guest) and 1.6 GiB in 11 minutes (3835 MiB guest) of gameplay.

What this says: the game's footprint is the game's (5.5-5.9 GiB anon+swap; its `shmem` peaks at 41-64 MiB, so Venus rings, command-stream shmem and blob shadows are small in the process; wine's own helpers are
under 100 MiB), and `Borderlands 4` on a PC is a 16 GB-RAM title ([INFERENCE]: nothing here measures native), so the process is not larger than native; the guest is just smaller than its working set (game 5.5 +
Steam 0.9 + desktop 0.3 GiB against 3.8-4.8 GiB of RAM).  The kernel side is a fixed 0.6-0.8 GiB: Unevictable 253-334 MiB (281 MiB at most samples; it follows the guest's virtio-gpu GEM memory, see the next
paragraph), Slab 230-315 MiB, PageTables 33 MiB, vmalloc 33 MiB, plus Shmem 290-800 MiB (tmpfs and GEM objects).  SwapCached is 0.4-1.6 GiB of the 3.8 GiB at any moment (pages both
in RAM and in swap: the thrash signature, reclaimable at once but counted as not free), and 3.0 M file refaults / 1.4 M anon refaults in the 9 minutes after the guest boot (the 8.545 Ms vmstat) say the page cache
(0.5 GiB) is far below the game's mapped asset set.  zswap: the log has `zswap.enabled=1` on the command line but no zswap counter anywhere (the sampler read neither `Zswap:` nor debugfs), so the pool size was not observable.

What was added so the next run answers the rest (`compositor/src/guest_sampler.h`, host test `compositor/tests/guest-sampler.sh`, mawk and busybox awk): the periodic meminfo now carries `Zswap`, `Zswapped`,
`Mlocked`, `Active(anon)`, `Inactive(anon)`; a 3-minute read-only scan (`GS_MEMCLASS_SH`, not waited for, `timeout -s KILL 30`) prints `guest-memclass rollup` (smaps_rollup Pss anon/file/shmem + swap of the three biggest
processes), `guest-memclass pid= comm= class= vmas= size= rss= anon= swap=` for the biggest process's mappings by class (heap, anon, stack, `dri` = the virtio-gpu/DRM device mapped into the process, `shm`
= memfd/dev-shm/SysV, `assets` = .pak/.utoc/.ucas, `lib`, `pe` = Windows images, `cache`, `file`), and the zswap counters and parameters (`zswap-counters`, `zswap-params`, `na` where unreadable).  Nothing in the stack
was found that inflates a process's footprint beyond native; the levers left are the guest/host memory split (a setting), Steam's web UI (0.5-0.9 GiB incl. swap, started by the guest image), and the guest kernel.

#### The guest's Unevictable memory is the virtio-gpu guest backing (2026-12-18)

Unevictable (253-334 MiB, 281 MiB at most samples, whatever the guest RAM size) is the guest-RAM backing of the virtio-gpu shmem GEM objects: sampled together over the whole 2.4 h collector log, the guest
kernel's own `ps5: vgpu ... gem mib=` is always Unevictable + 31-32 MiB (that difference is one 4K dumb buffer, [INFERENCE]: its contiguous scanout pages are not on the unevictable LRU), and gpud's `backing_live` equals Unevictable to the MiB
(313 / 281 / 281; 307 / 275 / 275; 284 / 253 / 253; 357 / 326 / 326; 336 / 304 / 305; 223 / 192 / 192 at the 5-context boot state).  The mechanism is upstream's: `drm_gem_get_pages` (drivers/gpu/drm/drm_gem.c)
calls `mapping_set_unevictable` for every shmem-backed GEM object, and the host reads and writes those pages in place (RAMMAP / in-place iovs), so they must stay resident and cannot be swapped; none of this
tree's other `unevictable` sources applies (`mlock`, `shmem_lock`/SHM_LOCK, secretmem, ramfs, i915/panfrost/lima are not in the PS5 guest's path; Mlocked was not sampled until now; HOST3D blobs are VRAM objects with no guest pages).  It
is what a QEMU virgl guest pins too: nothing is wrong, but it is memory the game does not get.  What it is made of is not in the logs (the gem line has only a total, 370-720 objects, 22-24 live contexts):
a few 4K-class 3D render targets / pixmaps (the 5-context boot state is 30 objects holding 223 MiB, 192 of it pinned: about six 4K buffers) and a few hundred small Venus guest shmem objects (stock Mesa: an 8 MiB command-stream pool and a
1 MiB reply pool per Venus instance) are the candidates, [INFERENCE] until the next run.  The kernel now prints `ps5: vgpu kinds n/KiB/bigKiB blob= virgl= res2d= dumb= cold virgl= res2d=` (lkl-freebsd
`virtgpu_gemkind.h`): per kind the live count / KiB / KiB of objects at least 1 MiB, and for the 3D and 2D resources the part never the target of a TRANSFER_TO_HOST / FROM_HOST ("cold": GPU-only render targets
and textures).  If `cold` is most of `virgl`, attaching the guest backing lazily (on the first transfer, mmap, vmap or export) would hand that memory back; if `blob` dominates, it is stock Venus pool sizing in the guest image.

### Shader-compile throughput of BL4: where a compile ring's time goes, and what the stage pool can and cannot do (collector pf95b, 2026-12-18)

From the `radv/ps5 slow pipeline` lines (10,864 of them), the ring profile and the guest `/proc/stat` samples.  **Load phase** (7.60-7.90 Ms): 2,243 slow graphics creates took 1,560 s of wall (avg 695 ms): 1,068 s
compile, 489 s the in-flight dedupe wait, and only 672 s of CPU; 883 of the 2,243 (39%) were waiters (compile under 50 ms: they waited for another ring's compile of the same pipeline), 476 computes 424 s wall /
272 s CPU.  In the 7.80-7.86 Ms minute: 826 creates, 10.7 rings busy on average, the compile threads' CPU 3.6 cores of the game's 13 logical CPUs, 4.2 ring-equivalents sleeping in the dedupe wait; a ring's wall is 0.78 s
against 0.26 s of CPU, and 10.7 busy rings of the 12-13 (about 85% occupancy) at 0.78 s each is the 13.8 creates a second the minute did (826 in 60 s): the rings are saturated, the CPUs are not.  The off-CPU share of a compile (37% of the graphics compile
time, 35% of the compute) is the allocator mutex the slab (`253c85760d`) and the C++ `new` wrap (`ac7de81751`) take away; those are not measured yet (the log predates them).  **In game** (8.75-8.95 Ms): 392
graphics creates in 180 s, 1.4 compiles in flight, 0.84 cores of compile CPU, 630 ms wall against 374 ms CPU each, the guest almost idle (`/proc/stat`: 0.2-0.6 cores busy, 8 idle, 4 in iowait: swap); the machine
has room, each pipeline's latency is what the game waits for.

What there is to change: (1) **ring count** is the guest's (one Venus thread-local ring per pipeline-creating thread: 12-13, set by the game's compile pool and the 13 vCPUs); the host cannot raise it, and a host-side
asynchronous create is not an option (the guest waits for the result).  (2) **Priority**: the compile rings and the main ring are all FIFO 700 (`gpud venus sched ... policy=1 priority=700`), the guest's vCPUs
740, the core's kthreads 680; neither phase is CPU-bound, so there is no evidence for changing it; the contention that could cost the main ring is an SMT sibling shared with a compile thread (`venus_place`, off by
default; the log shows SMT pairs exist, threads_per_core=2, but no run used `ring=auto`).  (3) **Pool size**: RADV and ACO have no thread pool in this tree (no `util_queue`, no deferred operations; upstream
RADV does not compile a pipeline's stages in parallel either), so the pool is new: Mesa patch 0130, `radv_ps5_stage_pool.{c,h}`.  (4) **Per-stage parallelism** is bounded by the shorter stage of a pipeline: on
the host (real RADV/ACO over the AMDGPU noop DRM shim, navi10) one create at a time goes 105 to 63-69 ms with balanced stages, 78 to 60 ms pixel-heavy, 272 to 231-250 ms vertex-heavy; two concurrent compile
threads gain 45% (the in-game case), three with four spinning threads 2-6%, four or more nothing (the cap of 4 keeps the helpers out of a busy machine: a cap of 5-8 buys 8-10% there and a 3 ms wake delay for other
threads).  The console's VS:FS split is not known: the slow line now carries `stage_ms=` for it.  Expected [INFERENCE]: a pixel-heavy UE split saves 15-25% of an in-game create's CPU part; the load phase is rings-
and-dedupe-bound and gains from the allocator work, not from this.

### BL4 "application hang detected" (2026-12-19 00:03 launch) and what the host process's 16.5 GB RSS is (collector pf95b)

**The hang.**  The guest's UE crash context (`Saved/Crashes/UECC-...C159868041EC80D259BD309B2081C029_0000/CrashContext.runtime-xml`): `CrashType=Hang`, `GameThread timed out waiting for RenderThread after 120.00 seconds`, 621 s after start; the
render thread's stack is a plain `ntdll` wait.  The gpud log: from 2.644 Ms `venus linear shared_live=335544320 refused=35 -> 162` and 160 `venus blob refuse ctx=40 size=33177600 flags=0x3 reason=backing-unavailable status=12` (a 4K image, one per
0.5 s) with 267 MiB of flexible memory free: `shared_live` was exactly `VENUS_LINEAR_MAX_LIVE` (320 MiB, ten images; nine were live before the game recreated its swapchain), the swapchain recreation never got its images, the main ring went quiet
from 2.70 Ms (`ring_batches` +0.1 M in six minutes, +6 M before) and Unreal's watchdog ended the run.  The cap is now 480 MiB (the flexible-memory floor, still enforced, is what bounds the images).  Backing the images by balloon runs or direct memory was
examined with BalloonHeapReview and is not sound: a run is 32 MiB of pinned guest RAM per image from a guest the core protects (BL4 runs it at 3.8 GiB, swap-bound: no run would be offered), nothing consumes a run's pointer for the zero-copy window (the
flexible route hands the compositor an shm fd, the direct route returns -1 for runs) and VideoOut accepting a sub-range of the guest donation was never tried.

**The 16.5 GB RSS is mostly one 2 MiB block.**  `ki_rssize` counts page-table entries of direct-memory mappings, not distinct memory.  Over the same session `own-vmmap` says resident pages of default+file+other regions are 1.4 GiB and
`direct_resident` 32 KiB (device-backed, not counted there), and rss = default_resident + direct_virtual to the percent (2979 s: direct_virtual 15.68 GB = 14.6 GiB, + 1.28 GiB = 15.9 GiB = rss 15.92 GiB).  The step that made it 15.3 GiB:
at 2.25-2.37 Ms (BL4 start) `direct_virtual` grew 10,787,405,824 -> 15,062,433,792 (+4,275,027,968) and RSS 11.70 -> 15.30 GiB while `fe: prt sparse_mib` went 0 -> 4096: Mesa's sparse emulation (`radv_ps5_prt.c`, `ps5_prt_bind_zero`, 2048
map calls) maps ONE 2 MiB zero block under every unbound page of vkd3d-proton's 4 GiB reserved buffer; when the game ended `direct_virtual` fell 15.90 -> 10.86 GB and RSS to 11.14 GiB.  So 4 GiB of the RSS is the same 2 MiB mapped 2048 times;
the rest, 11.5-12 GiB, is an upper bound on what the process holds ([INFERENCE]: other aliases, such as guest RAM mapped through more than one window, are not excluded; the vmmap census does not itemise direct regions).  Nothing grows without bound: after the last step (2.69 Ms) RSS rises 0.07 GiB in 8 minutes (RADV's game device
3356 -> 3468 MiB VRAM, win32 buffers +73 MiB, `prt bound` flat at 466 MiB, 155 threads flat).  The beacon now prints `fe: rss-split rss_kb= prt_zero_alias_kb= rss_less_alias_kb=` (the alias is sparse_mib - bound_mib); the compositor's
`VideoOut pressure` / `own-rss` lines keep reporting the raw RSS, which is why they say 16 GB on a console that cannot hold that much.

### Every way a SUBMIT_3D, or a whole context, fails with 0x1200, and what now says which (2026-12-19)

The BL4 crash at 01:45:36 (guest clock) was one burst of `response 0x1200 (command 0x207)` from the `vkd3d_queue` and `vn_wsi[0,0]` threads of one process within a microsecond.  Stock Linux prints only the response code, so a lost
context, a context destroyed under a submit, a refusing renderer and a transport error looked alike, and no host log of that time was found (the collector's file has the two `ctx LOST` lines of an earlier ctx 28 and none after; the compositor's ring replays 13 s).  `[INFERENCE]` the
cause was a host Venus context ending at once; which way is exactly what could not be told.  The error answer now carries the reason, the host and the guest both print it, and `gpud` names the check that closed a connection.

**On the wire.**  The error response's header has 3 spare bytes (`virtio_gpu_ctrl_hdr.padding`, zero before): `padding[0]` = why THIS command failed (`GW_*`), `padding[1]` = why the context it belongs to is gone (`GL_*`), values in
`core/dev/dev_gpu_why.h` (append only, `tests/virtgpu_why_host.c` checks the guest's name table against the core's).  The guest driver prints both names with the pid in its (rate-limited) error line and keeps a ledger, printed with
the 15 s `ps5: vgpu fences` line: `ps5: vgpu resp-err n=N lost_ctx=M last resp=0x1200 cmd=0x207 why=ctx-not-live lost=server-eof pid=P`.  That line is in the guest journal, so it survives a collector that was not running.

| path (core, `dev_gpu.c` unless noted) | answer | `why` / `lost` | host line |
|---|---|---|---|
| SUBMIT_3D header, size or segment list invalid (`do_submit`) | 0x1205 | bad-submit | counted (`malformed`) |
| no context with that id (never created or destroyed) | 0x1204 | ctx-unknown | `ps5: gpu SUBMIT_3D refused ctx=N why=ctx-unknown` (1st, 2nd, 4th... within the budget) |
| context lost earlier | 0x1200 | ctx-not-live / the kind that took it | `ps5: gpu SUBMIT_3D refused ctx=N why=ctx-not-live lost=K origin=func:line refused=R`; at CTX_DESTROY `ps5: gpu ctx destroyed id=N after loss ... refused_submits=R` |
| ring index beyond the context's rings | 0x1205 | bad-ring | counted |
| virgl renderer quarantined (sticky vrend error) | 0x1205 | renderer-quarantined | `ps5: gpu virgl renderer quarantined` (existing) |
| segment list allocation failed | 0x1201 | no-memory | counted |
| renderer refused the stream, context lives | 0x1205 | stream-rejected | `gpud virgl submit2 rejected` (existing) |
| malformed virgl stream, context lives | 0x1205 | stream-invalid | counted (`malformed`) |
| Venus ring sync could not be created | 0x1200 | sync-create / the kind of the errno | `ps5: gpu ctx LOST ... why=` |
| the submit's wire exchange or fence wait failed | 0x1200 | submit-failed / server-eof, server-timeout, protocol, wire-io, cancelled | `ps5: gpu ctx LOST id cap origin=func:line why=K [wire phase err]` |
| waiting for the server (SUBMIT_STATUS, attach, blob) when the context was lost or destroyed (`ctx_release`) | 0x1200 | pending-lost / the kind, or `destroyed` | the LOST line, or none for a guest CTX_DESTROY |
| pending fence completed with failure (`ctx_fail_fences`) | 0x1200 | fence-lost / the kind | same |

Loss kinds (`GL_*`): server-eof (gpud closed the connection), server-timeout, protocol (unsolicited bytes, bad reply), wire-io, cancelled, watch-arm (kqueue registration failed), poller-broken (the kqueue wait failed for good:
every context goes), doorbell-eof, socket-eof (idle socket hit EOF), renderer-reset (the virgl renderer connection was re-established: every virgl context of the old one), retire-proof, blob, attach, transfer, scanout,
scanout-queue-full, destroyed (CTX_DESTROY with commands still waiting: the guest's process ended under its submits).  Every `ctx_lose()` call site passes its kind; the origin `func:line` is in the host line.
The host lines share one budget of 8 per 10 s (`GPU_WHY_LINES`); the lines that did not get through are counted into `suppressed=` of the next.  A context that fails at CTX_CREATE (connect, handshake) is in the table as lost with the same
reason and a `ps5: gpu ctx LOST ... origin=ctx-create` line.

**gpud.**  The core sees only EOF when gpud closes a connection, so gpud's own closing line is the reason: `gpud vtest closing ... reason=R why=W`.  `why` is new and names the check that failed a SUBMIT_CMD2 handler:
submit-bad-args, submit-bad-batch, submit-pending-limit (4096 unretired fences on one connection), submit-fence-exhausted, submit-sync-invalid, submit-alloc, vrend-fence, core-submit-refused (the Venus context is gone),
core-fence-refused.  `venus context N lost: render socket or fence watch closed` (the render worker's end) and `venus_context_lost` (shutdown of the connection) are unchanged.  A connection that closes with pending fences or waits is
now always logged (the first 32, then one per power of two) even when its reason is the routine `peer-recv-eof`: that is the guest's process ending under its submits.
Correlate a core `ctx LOST` with the gpud line by time and by `name` (the guest process, `lkl-gpu` for the compositor).

Checks (kvmhost): `tests/core_gpu_host.py --only why` (every refusal and the loss kinds from a killed connection), `--only why_storm` (12 lost contexts, 8 lines), `--only lost`, `--only virgl_stream_status_abort`; also with
`--ctx-trace` and `--asan`; mutants (reason not written, not rate-limited, destroy kind dropped, kinds swapped, ...) each fail one of them.  `[INFERENCE]` the gpud change is untested on the console and was only syntax-checked on the Venus-only
configuration of `vtest.c` (the virgl configuration needs generated headers the host does not have).

## Pipeline creation beside the main ring (patch 0170, `PS5WL_VENUS_PIPELINE_JOBS`, 2026-12-19)

**Finding** (Mesa 26.2 `vn_pipeline.c`, read in the build tree; BL4 pf205 PC samples). A guest thread that created a device, a command pool or a descriptor pool sends its `vkCreateGraphicsPipelines` / `vkCreateComputePipelines` asynchronously (no reply) on the context's **shared primary ring**; every other thread uses its own 16 KiB TLS ring with a synchronous `vn_call`. The ring thread ran each create to completion before it read the next command, so one compile held up the commands of every recording thread behind it. Native RADV blocks only the thread that called it. The pf205 main ring's sampled ops: `vkCreateComputePipelines` avg 116 ms, max 273 ms; every other op <= 10 ms; in the 797-1037 s block the main ring sat 100 % in a create (61 % on the SDK heap mutex, 9 % in `mesa_db_lock`) while the guest ran at 2 fps. `[C]`

**Mechanism** (main ring with stream workers only). `vkr_streams_dispatch` hands a no-reply create to `vkr_pjobs_offload` (core in virglrenderer's `src/venus/vkr_pipeline_jobs.{c,h}`): it decodes once with a capture copy of the dispatch table to learn the command's extent, the pipeline ids it makes and the object ids it names (layout, render pass, base pipeline, shader modules, cache, `VkPipelineLibraryCreateInfoKHR` libraries; up to 24, else it waits for everything), copies the bytes and queues them (backpressure: 256 jobs or 16 MiB). `vkr_pipeline_jobs` workers (default 3, `PS5WL_VENUS_PIPELINE_WORKERS`, at most 8) decode the copy again and run the normal handler: the object is added to the table when the native call returns, exactly as before. **No placeholders.** Kill switch: `PS5WL_VENUS_PIPELINE_JOBS=0` (the ring then runs every create inline, as in pf206 and before). The ring head is **not** pinned behind a job (the bytes are copied); order is kept where an object is used or ended:

| use | rule |
|---|---|
| a decoder lookup that misses a pipeline id (`vkCmdBindPipeline`, base pipeline, library) | waits for the job making that id, then looks again (the hot found path is untouched) |
| `vkDestroyPipeline` | waits for jobs naming it as base or library |
| `vkGetPipelineCacheData`, `vkMergePipelineCaches`, `vkDestroyPipelineCache`, `vkDestroyRenderPass` | wait for the jobs naming that object |
| `vkDestroyDevice` (and stop) | wait for all jobs / run the queue down |
| `vkDestroyShaderModule`, `vkDestroyPipelineLayout` (DXVK / vkd3d send them right after the create) | **deferred**: the native destroy and the table removal run when the last job naming the object ends, so the ring does not wait for the compile it was freed from |
| a create **with a reply** (`FAIL_ON_PIPELINE_COMPILE_REQUIRED` / `EARLY_RETURN` probes), ray tracing, a duplicate id, a saved decoder state | inline, as before (`inline_reply` counts the first kind) |

A failed create leaves no object, so a later use is fatal exactly as before (tested in both modes).

**Host test** `tests/venus-pipeline-jobs.c` (fake driver, 150 ms compile; plain, ASAN+UBSAN and TSAN `setarch x86_64 -R` all pass): 300 resets queued behind one compile are done after 152.7 ms with the ring compiling, 0.7 ms with a job; a module destroy behind a compile 150.2 ms vs 0.2 ms, a layout destroy 300.2 ms vs 0.2 ms (that compile is the doubled one) (the native destroy comes after the compile ends, also when two jobs of different length name the module); six compiles 901 ms on the ring thread vs 301 ms on three workers; stop with three 300 ms compiles queued 251 ms; the same native calls in both modes; DestroyPipeline destroys the handle the create made. `[H]`, fake driver, not a measurement of the console's compile.

**Longest inline op per window** (the measurement asked for): every non-descriptor command of the main ring is timed; each 15 s window prints `gpud venus inline ctx= ring= cmds= total_us= max_us= max_op= over1ms= over1ms_us=` (ops over 1 ms counted separately). `gpud venus pjobs ctx= ring= workers= jobs= mib= run_ms= run_max_ms= queue_ms= queue_max_ms= max_queued= failed= touch_waits= touch_ms= destroy_waits= destroy_ms= all_waits= full_waits= inline= inline_reply= deferred_destroys=` is the job side (`run_*` the compile time spent on workers, `queue_*` the wait before a worker took it, `touch_*` the ring's waits at a lookup). Before (pf205): max op 273 ms (`vkCreateComputePipelines`), others <= 10 ms; after: `max_op` should no longer be 66/67 (the create opcodes) unless `inline_reply > 0`, and `max_us` should fall under ~10 ms. Run BL4 twice on the same build (the second run has the shader cache warm, the first does not). `[I]` until a console log shows it.

**What it does not fix.** The compile work is still done, now on up to three more threads beside the 12 compile rings (more concurrent allocations against the SDK mutex; the 384 MiB slab, pf206, is meant for that). It does not make a compile faster. A `touch_ms` that is large means the game used a pipeline whose create was still compiling: that wait is native's too (the thread that called the create would have been inside it).

## The first console run of the Venus placement, and what BL4's in-game frame rate follows (live collector, pf166 / frontend pf207, 2026-12-19)

Source: `logs-9530.log` of `collect-pf95b-20261214T222032Z`, the session started 208 s into the compositor clock, read at 1600 s (106 windows of 15 s of BL4 gameplay). `[C]`

**Placement did nothing.** Every `gpud venus place` line says `verdict=request ... rc=1 now=1fff`: `pthread_setaffinity_np` was refused (EPERM) for the ring (`request=c0`) and for each worker (`request=3c`), `now` stayed `1fff`, and the topology probe, which moves a helper thread to each CPU, learned nothing (`gpud venus topo probed=1 cpus=0 of 15ff numbering_mismatches=0`, so `topology=guess`). The ring thread therefore ran on all 13 Game CPUs: `gpud venus cpus` says 400-700 migrations/s with 51 % of them crossing a CCX, at 90-95 % thread CPU in the busy windows. `pthread_getaffinity_np` works (size 8). The one affinity call known to work from a user process is `ps5_module_loader`'s `pin_to_core`: `cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, 16, mask)` with a 16-byte set in the kernel's numbering (`internal = 15 - user`). `venus_place_set` now tries the SDK call first and, when it is refused, that raw call (`via=2` in the `place` line, `via=1` the SDK call, `via=0` neither has worked). A request never contains a system-only (user 13-15) or gated (user 9, 11) CPU, i.e. none of the kernel's 0, 1, 2, 4, 6, so a wrong guess of the numbering can land a thread on other Game CPUs but not where it cannot run. `[INFERENCE]` that the raw call is accepted: it is untested on the console; the next log's `place` lines show `rc=` and `via=`, and the `now=` mask shows whether the set took. `[H]` the Linux host build compiles the SDK-call path only.

**The in-game frame rate follows the guest's memory, not the main ring.** Over the 106 windows (guest `MemTotal` 3.9 GiB for the whole session, balloon `actual=0 lent=0`, the GameThread at rss 1.5 GiB with 4.1 GiB in swap, swap used 6.1 GiB, `MemFree` mostly 14-50 MiB (peaks 233-540 MiB right after a level change), zswap pool 0.72-0.80 GB = the 20 % cap, `pool_limit_hit` 12.0k -> 16.5k while we watched):

| guest memory stall per 15 s (`/proc/pressure/memory` some) | windows | mean fps | median fps | mean longest frame gap |
|---|---|---|---|---|
| < 300 ms | 10 | 17.5 | 18.6 | 264 ms |
| 300-1500 ms | 19 | 12.1 | 13.5 | 923 ms |
| 1500-3000 ms | 18 | 11.2 | 10.7 | 1269 ms |
| >= 3000 ms | 16 | 4.5 | 3.9 | 3386 ms |

corr(memory stall, fps) = -0.61 over 63 windows; windows with `pswpout >= 10000` pages 29, mean 6.7 fps; with `pswpout < 1000` 16 windows, mean 15.6 fps. The worst gaps (17.4 s at 1065 s, 6.3 s at 871 s) are windows with 8-11 s of memory stall in 15 s, 52-73k pages swapped out and 1-1.5k direct-reclaim stalls. `Out of puff! Can't get 1 pages` (virtio_balloon) was logged twice: the balloon policy asks for 278528 pages (1088 MiB) with `free_direct` of 53-92 MiB and the guest has nothing free to give it. The memory is the guest's size (a settings value; not changed here).

**The ceiling when memory does not stall is the guest's descriptor-update stream.** In the 22 fps windows (1125-1185 s: `pswpout` 0, memory stall 28-207 ms, p99 frame 100 ms) the main ring ran 630-680k commands/s (29k per frame), batches of 1.5 commands, 37-41 % of the wall in batches and 88-94 % thread CPU; the same ~650k commands/s as the producer-bound burst of the pf205 run. The ring is waiting for the guest between short batches (`cond`/idle samples 30-45 %), so the producer, the game thread that encodes 29k small commands per frame at ~1.5 us each, sets the rate. A ring change cannot raise it past that; fewer or larger commands from the guest (descriptor update templates, or coalescing in the guest driver) could. `[I]` for the cost split, `[C]` for the rates.

**Main ring on the SDK heap mutex is a load-phase effect.** `heapmtx` share of the main ring's PC samples: 40-50 % in 660-830 s (compile-heavy, 3-9 slow creates/15 s), 0-1 % from 1050 s on; in the late 3-5 fps windows (1275-1300, 1395-1425, 1530) the main ring is not blocked (`run` 44-92 %, no slow creates): those are the memory stalls above. So the pipeline jobs (0170) help the load, not the steady frame rate; the "minute to catch up" after a load or a fast travel overlaps the cold compile (this session's creates 46 in one 15 s window at 765 s, max 2.6 s) and the swap-in of the new level's pages.

### Why "spill to guest memory" did not engage: what the live collector shows at each guest size (2026-12-19)

The guest's RAM and the GPU's direct memory are one 12.28 GB pool (`pool 12280922112 bytes` in every `BO allocation failed`).  RADV's device-local heap is what the guest's donation leaves: **guest RAM 2880 / 3904 / 4928 / 5952 / 6976 / 8000 / 10048 MiB
gives `RADV device-local target` 7680 / 6656 / 5632 / 4608 / 3584 / 2560 / 512 MiB** (`override_vram_size` 1.5x that).  The spill is the same pool seen from the other side, so there are exactly two ways to place a buffer when the direct pool is dry:
the SDK's *flexible* memory (`flexible memory configured=1073741824 available=939524096`: 0.9 GiB, per buffer at most 64 MiB, 128 MiB live, and 256 MiB of it left free for the 4K swapchain images: `radv_ps5_spill_fits`)
and the guest's balloon (groups of guest RAM the guest gave up).  Nothing else exists, and the balloon is the only one that scales with the guest.  What each log shows:

* **10048 MiB guest, device-local 512 MiB** (collector, session at 5377 s): 14 identical 57,638,912-byte allocations and then 33/67 MB ones fail at once: `radv/ps5: direct alloc bytes=57638912 ... largest=37748736 rc=0x80020023 scatter=0
  scattered_pieces=0 spilled=0 ... (flexible spill live 0 KiB, 0 total)`, `zink: couldn't allocate memory: heap=4`; the balloon was empty (`QUERY target 0 actual 0`), each allocation made one QUERY and returned (13 extra `ctl op=balloon` calls) and there is no
  `balloon gave up` line: [INFERENCE] this is the build before Mesa 0128 (the allocator read QUERY once, recorded the demand and returned false; no bounded wait).  The heap snapshot at the same time says `balloon_mib=2560 gtt_mib=2871`: RADV advertised
  2560 MiB of GTT that the guest had not inflated.  The balloon stood at 544 MiB 200 s later, `lent=9 MiB free_direct=2 MiB`: it works, but only after the failures.
* **3904 MiB guest, live now** (session at 1687 s): the policy asks `target 0 -> 278528 pages (kept 16384 / kept 0)` every 80 s with `free_direct` 59-92 MiB and 6 contexts; the core refuses because the guest is the thing that is short (MemAvailable 421 MiB of 3835,
  6 GB of 12 GB swap used, `Out of puff! Can't get 1 pages` from the guest driver); RADV logs `balloon gave up after 609 ms: can lend 0 target 0 lent 0` (8 lines).  The core's protections (cap 25 %, the pressure hold, the AIMD ceiling, the
  MemAvailable raise guard, soft pressure, the inflation give-up after 2 s) are all designed so that the guest wins, and in a swap-bound guest every one of them is true: **the balloon can never engage exactly when the GPU needs it.**
* BalloonHeapReview's accounting of the 4096 MiB donation session agrees: a balloon of 0 pages, MemTotal 3835 MiB from boot, the game + Wine + Steam + kwin wanting 8-9 GB.

What changed (untested on the console): gpud flags the balloon TARGET `STARVED` for 60 s after an allocation could not be served, and the core then lets the GPU win (cap 50 %, no hold / ceiling / guard, no soft pressure, no give-up; an OOM kill
still wins), see docs/PS5_GPU_BALLOON.md in lkl-freebsd; RADV's bounded wait is 12 s with a 4 s stall bound (Mesa 0131, was 3 s / 1.5 s).  What it cannot do: take memory the guest does not have without the guest swapping harder.  A guest with less
RAM than the game's working set stays slow; the donation size is the lever (3649 MiB of direct memory were free after the 4096 MiB donation).  Not done: a kvmhost test with real Vulkan allocations through Venus (kvmhost has no console GPU, no Venus guest);
what exists is the host model of the allocator + policy (`deps/mesa/tests/radv-balloon-place.c`), the policy's poll test and the core balloon host tests.  Also seen: the root filesystem of kvmhost is 100 % full (the collector's 21 GB log), which will stop the collector.

**Review of 63d3db1 (the ring's default role is `ccx`, the workers' `auto`) against the live run (2026-12-19).** Kept. Its model (kvmhost, one L3) finds a ring pinned to one SMT pair 0-7 % slower than free and a CCX-sized set equal to free, so the CCX is the safer request for the ring; the console's real cost of crossing a CCX is still unmeasured, and the live log says the ring crossed one in 51 % of its migrations (400-700/s), which a CCX set removes. One gap closed with it: `ccx` had no guess, so a ring whose topology probe failed (the pf166 run's probe found 0 CPUs because every affinity call was refused) got no placement at all, where the pair guess used to give it one. `ccx` without a topology now requests the console's CCX of CPUs 0-7 (`VENUS_PLACE_GUESS_CCX`, the place lines of the BL4 runs give aux 0-7 as CCX 1) less the gated ones, which holds the pairs the workers' guess uses. Nothing of this is placed until the affinity call is accepted (see the raw cpuset fallback above). `tests/venus-place.c` pins the guess.

## The shader cache database: writes and compaction beside the readers (Mesa 0133, 2026-12-19)

**Finding** (BL4 pf205 capture, PC samples of the Venus main ring). Eleven pipeline creates finished together at 623-640 s with 17.4 s of wall and 0.2 s of CPU each, and 97 % of the ring's samples in that window were in `mesa_db_lock` (called from `mesa_cache_db_read_entry`); in the 797-1037 s block (2 fps, an idle guest) 9 % of the ring's samples were in it too. `mesa_cache_db.c` held the one database mutex across a compaction's whole copy and across every entry write, and the pf205 database had reached its 1 GiB limit. `[C]` for the samples; the compaction as the holder is `[I]` (no sample names the holder).

**Change** (`deps/mesa/patches/0133-ps5-cache-db-owned-writes-and-compaction-beside-the-readers.patch`, owned database only; the shared-file path is unchanged). `write_mtx` serialises one writer or compaction at a time (lock order `write_mtx` then `flock_mtx`). An entry write is a `pwrite` outside the lookup lock; `data_end` and the index offset live in memory. A compaction copies the kept entries to `*.compact` files without the lock (paced by `MESA_CACHE_DB_COMPACT_MBPS`, default 64, 0 = unpaced, so it does not take the disk from the guest), locks and renames the new files, and takes the lookup lock only for the swap (hash offsets updated, evicted entries removed, the dirty-time list filtered, streams and descriptors replaced). The old descriptors close when `reads_busy[old generation]` drains: a lookup that took the old descriptor before the swap finishes its `pread` on it. A failed compaction keeps the old database and is retried after 30 s.

**Host test** (`deps/mesa/tests/cache-db-compact.c`, run by `cache-db-reads.sh`; real files, the real `mesa_cache_db.c`): a database at its limit is compacted while four threads look up surviving entries, two look up entries that go, and three write; no lookup misses or returns another entry's bytes, the slowest lookup is 0.4-1.5 ms against a compaction of 0.4 s (96 MiB) or 4.2 s (1 GiB at 160 MB/s pace, 35k lookups meanwhile), the writers that waited succeed, the evicted entries miss afterwards, the files hold exactly the survivors and the new entries, the old descriptors are closed, a reopened database serves them; the readers sleep 300 us between taking a descriptor and reading with it (the window the swap must wait for), and a second database checks that the access times of entries the swap evicted are not used after it freed them. Plain, `SAN=address,undefined` and `SAN=thread setarch x86_64 -R` pass. Seven mutants are killed (lock held across the copy: deadlock; evicted entries left in the hash; offsets not updated; old descriptors leaked; no write lock; dirty list not filtered: ASAN; no drain of the readers). `[H]`; the console's disk is not modelled. Without the patch the lookup test of `cache-db-reads.sh` fails as before.

## What the guest side of a command costs: not the ring, not the memory type; the guest's syscalls and faults (live BL4 run, 2026-12-19)

The question: BL4's no-stall rate is ~22 fps = 29k main-ring commands per frame at ~650k/s, ~1.5 us of guest time per command where a native `vkUpdateDescriptorSets` is ~0.1 us. Sources: the live collector (`logs-9530.log`, `gasp-9535.log` `vec=s<syscalls>,f<faults>` counters, guest `/proc/stat` and `/proc/lkl_projection` samples) and read-only guest reads (a timing loop of null syscalls, `/proc/<pid>/maps`). The game was not in gameplay and then the guest hung (a `virtio_gpu_pf_ioctl` stack in the guest log at 3462 s), so no per-thread guest profile of gameplay exists. `[C]` unless marked.

1. **Memory types: write-back on both sides.** The core's guest PTE template is `V|U|A` (+`RW|D`, `NX`) with no PWT/PCD/PAT (`core/target/ps5/ps5_ownpt.c:123`, docs/PS5_OWNED_PAGE_TABLES.md section 2.2), kernel PTEs the same (R9), and the DMAP alias of donated memory was switched UC -> WB at boot (`dmap_wb_switch`); the ring is `SHM_ANON` memory of gpud (ordinary WB). No UC or WC mapping of the ring, the reply area or the transport shared buffers was found in the code `[H]`; a PTE walk of the live ring page would confirm it and has not been done.
2. **The ring protocol is cheap.** Mesa's ring layout puts head, tail and status on three separate cache lines (`alignas(64)`), the head is already published lazily (0167), and the ring thread's notify pickups were 154 per 15 s window (12.8 us mean) against ~650k commands/s: the guest almost never has to kick the ring. `tests/venus-ring-bench.c` on the 5900X, producer and consumer on two cores with the consumer polling: the guest's submit (head load, copy, tail store) is 8-19 ns per command; the driver's generated `vkUpdateDescriptorSets` encoder ~100 ns, so the Venus part of the guest's per-command time is ~0.1-0.2 us of the 1.5 `[H, upper bound for the console's cross-CCX cost]`.
3. **The guest's CPU is spent in kernel entries.** In the 22 fps windows (1140-1180 s) the guest as a whole used 1.6-1.9 CPUs (`/proc/stat`; the busiest vCPU 30-41 %), the core counted 290-300k guest syscalls/s (13.5k per frame) and 10-30k guest page faults/s (`vec=s...,f...` counters), and a null syscall in the guest (`os.getppid`, loaded guest at the time) took **5.6 us** (`getpid` via libc 6.1 us; the vDSO clock_gettime path 60 ns). 300k/s x ~5 us is ~1.5-1.7 CPUs: the syscalls alone account for nearly all of the guest's busy time, and ~13.5k x 5.6 us = 76 ms of CPU per 45 ms frame spread over the guest's threads; the faults (fault_anon_w 3-20k/s, fault_file 2-30k/s, each ~7.6 us held in docs/PS5_SYSCALL_TIMING.md 8.2) add several ms per frame more. The idle desktop at 2 fps still makes ~106k syscalls/s and ~28k faults/s. A game thread that makes a few thousand syscalls a frame (futex is 61 % of them per the parent's sysprof) loses its frame time there whatever the ring does. `[I]` that this is the 22 fps cap: it is the only guest-side cost that is large enough, and it matches the busy time; no per-thread gameplay profile confirms which thread is critical.
4. **What was found on the core side (`~/lkl-freebsd`, not changed here).** The BOOT flags of the live session were `flags=0x213` with `ident_enabled=0`: `LKL_BOOT_F_FASTIDENT` (0x40: getpid/gettid/getppid/getuid... without the lease) is not set, although compositor/README.md says the PS5 recipe opts into it; `fastfx` (private futex wakes with no waiter, 0x200) is on and answers 65 % of ~107k wake attempts/s (14.1M of 40.7M refused, 13.3M of them because a waiter existed); a null syscall is 5.6 us against 2.7 us (SMP) / 0.8 us (UP) in docs/PS5_SYSCALL_TIMING.md and ~0.16 us native, and the design there (lease CAS, direct bind, flat scheduler) is the lever. The next console run should record the per-syscall table (`ps5: sys` / `PERF`, count and held time by syscall number) for a gameplay minute: that names what the game thread's syscalls are.
5. **What a Venus-side change can still do.** `vn_relax` (Mesa `vn_common.c`) makes a guest waiter `thrd_yield()` 255 times (ring seqno) or 15 times (the other waits) before it sleeps 160 us: every yield is a ~5.6 us syscall, so a reply that takes the ring 30 us to produce costs the waiting thread ~5 yields; the ring's reply latency (and the 2 us lazy-head idle publication, which a waiter is exempt from) is therefore also a guest syscall count. The ring line has no reply counter; it should get one (replies per window) to size this.

## Lazy backing of the guest's 3D resources: 280 MiB of pinned guest RAM the host never touched (2026-12-19)

Evidence: the guest's `ps5: vgpu kinds` at 01:43-01:47 (BL4 run): `blob=0/0/0 virgl=364/288156/281792 cold virgl=363/288140/281792` (n / KiB / big KiB): every pinned (`Unevictable`) guest page of the GPU stack was a virgl GEM object that was never the
target of a TRANSFER_TO/FROM_HOST, and gpud's `backing_live` equalled it.  (The `blob=0` is why no Venus blob ever reaches the core as a *guest* blob: Venus device memory is HOST3D blobs the host allocates; `do_blob_create` refuses `MEM_GUEST` /
`HOST3D_GUEST` because the core offers no guest backing for them.)  In a swap-bound 3.8 GiB guest the 280 MiB are pages the guest then swaps other memory out for.

What changed (lkl-freebsd, `kernel/drivers/gpu/drm/virtio/virtgpu_object.c` and friends; no guest image change beyond the kernel overlay): a virgl (3D, non-dumb, non-blob) resource is created with no guest pages and no RESOURCE_ATTACH_BACKING (`VGK_F_LAZY`).
`virtio_gpu_object_ensure_backing` (dma_resv-unlocked callers) / `virtio_gpu_object_backing_locked` (callers that hold it) allocate the shmem pages, dma-map them and queue ATTACH_BACKING first, once, when something needs the pages: the
TRANSFER_TO/FROM_HOST ioctls, mmap (the GEM `.mmap` hook), vmap and the dma-buf pin (`.vmap` / `.pin` hooks, called with dma_resv held), the primary plane (a scanout) and the cursor plane.  That is amdgpu's model (TTM populates a BO at its first
validation, not at creation).  The vq transfer builders refuse to sync an unbacked object (WARN, the device would refuse the transfer).  `ps5: vgpu kinds` gains `unbacked virgl=n/KiB`: pinned = bytes - unbacked.  The device needs nothing: a created
virgl resource without backing is valid, ATTACH_BACKING after commands that used the resource works once (`core_gpu_host --only virgl_late_backing`), a transfer ahead of the attach is refused with 0x1205 and the context lives.

Proof (kvmhost): a real Linux 6.12 kernel (stock tree + the overlay's virtio directory + `tests/virtgpu_lazy_qemu/lazy-2d.patch`, which makes the 2D resources QEMU's non-GL virtio-gpu can create lazy too, test build only) with lockdep, atomic-sleep checks and page
poisoning, in QEMU with `/dev/kvm`, PID 1 = `tests/virtgpu_lazy_qemu/init.c`, QEMU as the oracle (it answers a transfer without backing and a second ATTACH_BACKING with an error that the driver logs): 8 resources of 16 MiB: `Unevictable` +0 KiB;
one transfer: +16,300 KiB; one mmap + touch: +32,600 KiB in total; a dma-buf export alone pins nothing, its mmap does; 8 threads racing the first use of the same resource (transfer and mmap): exactly one attach; 2000 create/close: nothing pinned; no warning, lockdep or poison
report, QEMU's `-d guest_errors` log empty; 30 of 30 runs pass.  Mutants run on that kernel: no ensure in the transfer ioctl (QEMU refuses the transfer), no dma_resv lock in `virtio_gpu_object_backing` (hang), a second attach, an unset `shmem->sgt`, no laziness (the pinned memory is
there at creation): all fail the run; no ensure in `.mmap` survives (the pages exist either way and nothing reads them).  Also: `tests/virtgpu_gemkind_host.c` (the accounting, 6 mutants), `tests/core_gpu_host.py --only virgl_late_backing`.
Not proven: the virgl (not 2D) path in a real kernel (no virgl on kvmhost: no GPU render node), the LKL/PS5 kernel config (`CONFIG_LKL_PS5_SCANOUT_CONTIG` blocks are untouched dumb-only code), and anything on the console.

## The BL4 session's "hang" at 3462 guest seconds: the guest's shutdown, stalled behind a balloon wait that held the renderer lock (2026-12-19, collector pf95b, log 3661-3675 s)

`[C]` unless marked. The user quit at 3661.5 s (`quit prompt confirmed`, `guest shutdown request begin force=0`, the power button sent); the collector log ends at 3675.4 s (03:19:18 UTC) in a `WATCHDOG heartbeat>1s phase=videoout_idle_flip` line cut mid-print, and the guest has refused ssh since: the session ended, it was not a hung game. The guest-side stack that looked like a hang is the shutdown's: hung-task warnings at 5 s and 10 s for `steamwebhelper:2764` (D state), `virtio_gpu_queue_ctrl_sgs` <- `virtio_gpu_queue_fenced_ctrl_buffer` <- `virtio_gpu_object_attach` <- `virtio_gpu_object_create` <- `virtio_gpu_resource_create_ioctl` <- `drm_ioctl` <- `virtio_gpu_pf_ioctl_call` <- `sys_ioctl`, i.e. DRM_IOCTL_VIRTGPU_RESOURCE_CREATE waiting for space in the guest's virtio control queue (the guest said `ctrlq free=28/256`; kwin's pageflip timed out after 3 s and `response 0x1200 (command 0x104)` came back for RESOURCE_FLUSH; `vq dev=16/3 ... owned=113 stuck_ms=2007`: 113 descriptors the host had taken and not completed).

What the host was doing: three gpud vtest workers entered phase 3 together at 3661.261 s and stayed (13.3 s at the last sample). `fd=105 ctx=15 cmd=24` (a SUBMIT_CMD2 of a **GL** context: `libgallium` Zink frames under `libvulkan`) was inside `radv_AllocateMemory` <- `radv_alloc_memory` <- `radv_bo_create` <- `radv_ps5_counted_bo_create` <- `radv_ps5_memory_alloc_bo` (resolved with the pf205 libvulkan symbols), asleep in a libkernel call, and **held `virgl_lock` for 3.2, 8.3 and 13.3 s** (`stall-sample virgl_lock held_ms= waiting=2 holder=worker fd=105`); `fd=138 ctx=2 cmd=266 (ATTACH_RUNS)` and `fd=96 ctx=11 cmd=24` were waiting for that lock (`gpud_fair_lock`, `_umtx_op` op 8). The stderr of the window shows what the holder was doing: `radv/ps5: balloon gave up after 607 ms: can lend 0 target 0 lent 0`, `direct alloc ... rc=0x80020023 largest=0`, `MESA: error: radv/ps5: BO allocation failed ... sceKernelAllocateDirectMemory ... failed: 0x80020023`, `zink: couldn't allocate memory`, every ~607 ms for the whole window (22 times in 13 s): the browser's GL commands each allocated a texture or buffer, each allocation waited for a balloon that could not inflate (the guest had 3.9 GiB, 6.0 GiB in swap, `Out of puff`; the direct pool of 12.28 GiB had `largest_free` 0-5 MB) and failed, one after the other, **with the global renderer lock held**. A memory wait, not a Venus ring wait and not a lost reply (`gpu vtest stall ... op=0x109 waited_ms=3036` and the 3 s `RESOURCE_CREATE_GLOBAL` slow-requests are the queue behind that lock: `cpu_ns` 6 ms of 3.04 s wall).

The 12 s wait of Mesa 0131 (built after this session) makes the same shape worse: each failing allocation could hold the lock for up to 12 s. **Fix (Mesa 0136, vrend 0172, gpud):** the waiting client keeps its whole wait and no longer holds the lock for it. `radv_ps5_balloon_wait_for` calls optional pause/resume callbacks from its first sleep to the end of the loop; the winsys wires them to gpud's `ps5wl_gpud_renderer_wait_begin/_end` (exported from the executable, weak references in RADV), which, when the calling thread holds `virgl_lock`, call `virgl_renderer_wait_begin()` (new, vrend 0172: the conditions of a native draw span, `vrend_native_begin`: the thread's guest context current and owning its GL context, not ctx0, nothing pending, and the embedder's release hook agreeing, i.e. only on the paths that armed it and with no Venus read lease open) and so release the lock; `_end` retakes it in the lock's FIFO before the thread returns into the GL call it was in. vrend's current-context state is thread local and nothing of vrend runs on the thread in between, the same argument as for a draw; another client can bind only its own context or ctx0 in the gap. A thread that does not hold the lock (a Venus ring thread, or a draw span that already let it go) does nothing; a refused release keeps the wait under the lock as before and is logged (`gpud renderer-wait: lock kept for a balloon wait (refused= released= unheld=)`, 1st, 2nd, 4th ...). The Venus core lock (`control_lock`) is taken only for context create/destroy/close, which do not wait for the balloon, and is not released. `deps/mesa/tests/radv-balloon-wait-lock.c` runs the real wait loop, gpud's real fair lock and the real release logic (`gpu-server/vtest/gpud_renderer_wait.h`) against a modelled vrend and balloon with real threads: while A waits 1.5 s for the balloon, B and C complete 2697 lock sections (0 with the old behaviour or a refused release), A's wait is the whole 1.5 s, demand recorded once, the lock is back with A afterwards and never held by two threads; a give-up returns the lock before the verdict; a thread that does not hold the lock does not take another thread's hold away; clean under TSAN; four mutants (no ownership check, no pause, no resume on the normal exit, none on give-up) killed `[H]`. `[INFERENCE]` that the sleeping libkernel call under `radv_ps5_memory_alloc_bo` is the wait loop's sleep (the stack names the function, not the loop), and that the release point inside Zink's GL call is as safe as a draw's: vrend 0172 is not run on the host (no GL there), the argument is the draw span's. Console only.

## Guest RAM as the GPU's system memory ("GTT"): what exists, what was missing, what was built (2026-12-19)

Ruling: guest RAM and VRAM are the same memory on this platform (one direct pool), so what the pool cannot place belongs in guest RAM, slower, as amdgpu's GTT is system RAM.
**How guest memory reaches the GPU today.** Venus device memory is executed by the host's RADV from the command ring; a Venus blob is always host-allocated (`HOST3D`; the guest's `blob=0/0/0` counts are guest-backed
blobs, and the core refuses `MEM_GUEST` / `HOST3D_GUEST`).  So the guest cannot supply pages to one allocation; the only guest -> host page channel is the virtio balloon: the guest inflates 16 KiB groups, the core lends a group (`GET`),
RADV maps it with `sceKernelMapDirectMemory` (CPU RW + GPU RW, 16 KiB, no contiguity beyond the group) back to back at one GPU address; an exportable blob takes a run (`GET_RUN`, consecutive groups of one donated range).
**Sony GPU MMU constraints** (docs/PS5_OWNED_PAGE_TABLES.md, PS5_GPU_BALLOON.md): the SDK's map unit is 16 KiB; the grant validates against Sony's own vm map, so a raw-PTE (RAMMAP) window cannot carry GPU memory;
no physical contiguity beyond a group for a chain; a run needs consecutive groups of one donated range (up to 1 GiB per RADV).  I found no 22 MiB limit.
**What kept it from engaging:** the core's guest-always-wins guards (cap, hold, ceiling, MemAvailable guard, soft pressure, the inflation give-up: all true at once in a swap-bound guest; STARVED, lkl-freebsd 140e2d3476), the
driver's allocations (one reclaim pass, `msleep(200)` per failure), the budget (an empty balloon promised nothing, so a title sized its pools from the direct pool), the policy's 250 ms tick.
**Built** (see docs/PS5_GPU_BALLOON.md "GTT mode"): driver feature `VIRTIO_BALLOON_F_LKL_GTT` (reclaiming 16 KiB-group allocations, no OOM kill, pages stay counted as used RAM; real-kernel QEMU test, `tests/virtio_balloon_gtt_qemu.sh`);
Mesa 0137 (`ps5wl_radv_balloon_starved_pending`) + gpud (policy polls within 50 ms of a demand); Mesa 0138 (GTT heap = half of the guest's RAM, budget promises all of it not on loan).  Untested on the console; no Venus allocation
through all layers on kvmhost (no console GPU, no Venus guest).  Not built: a guest-side page provider at `CREATE_BLOB` (Venus never sends guest blobs), and the guest swap cost is the price of every byte the GPU takes from a guest that is short.

### Host test of vrend 0172 with a real GL renderer (`tests/vrend-wait/`, 2026-12-19)

What runs: the real gpud (`gpud-host`, `-Dvirgl_gl=true`, vrend in-process, **with 0172** applied to the virglrenderer tree, `-Dc_link_args=-rdynamic` so the exported wait hooks are in the dynamic symbol table) on Zink over lavapipe; three clients (`client.c`: GLES2, EGL surfaceless, FBO; each frame clears, draws a triangle over the whole target and reads four pixels back against what the frame must give) on Mesa 26.2's virgl driver with the vtest winsys in gpud's dialect (`deps/mesa/conformance-patches/0001`, plus `0002`: each client starts its resource ids at its own base, because clients of one gpud share one id space); and `layer.c`, a Vulkan layer loaded into gpud-host that pauses a `vkAllocateMemory` the way RADV's balloon wait does, through gpud's exported `ps5wl_gpud_renderer_wait_begin/_end`. The layer pauses the first allocation of `--min-bytes` or more (256 KiB) made by a thread that holds the renderer lock at a point where vrend lets it go (`begin()` released it), after B and C are drawing steadily and the layer is armed; client A starts after the arm and its context's first GL calls make the allocation. Which allocations are made under `virgl_lock` is itself a finding: resource creation, transfers and the 4-64 MiB texture, renderbuffer and buffer operations tried were all made by a thread that does **not** hold the lock (`unheld`, gpud's native helpers), the draw/compile spans release it, and the allocations of a new context's first GL calls are the ones made with it held, so that is the point the test pauses. One more allocation at start-up was refused (`refused=1`: held, release not allowed), which is the fallback working.

Results `[H]` (Ryzen 9 5900X, WSL2, Mesa 25.2.8 Zink/lavapipe on the host side, 1500 ms pause, 2 MiB allocation):

| run | frames of B / C inside the pause | longest gap of B / C | pixels |
|---|---|---|---|
| release (0172) | 250 / 250 (244-250 over runs) | 12-20 ms | every frame of every client right (A, B, C: 0 mismatches, A's after the resume too) |
| control (the pause sleeps with the lock held) | 0 / 0 | 1507 / 1508 ms | right |

`run.py --tsan` (gpud-host built with `-Db_sanitize=thread`, under `setarch x86_64 -R`) runs twice without a pause (22 distinct reports: Mesa's and lavapipe's own, `virgl_renderer_init`, `thread_sync` of vrend) and once with it: 40 reports, none outside the baseline, none naming the hooks, the fair lock or the native-span functions. A mutant of vrend 0172 whose `virgl_renderer_wait_end` does not retake the lock hangs a client and fails the run. The test checks that the pause is the whole 1500 ms, that the lock was let go (`released=1`), that the others drew, that all pixels are right, and that gpud's log holds no renderer error.

How to build it (nothing of this is in the tree): libepoxy 1.5.10 (`.cache/deps`, meson, `-Dx11=false -Dglx=no`) for the headers; a virglrenderer 1.2.0 tree with `gpu-server/core/patches/*.patch` applied (`-Dvkr_source`); `meson setup <dir> -Dvkr_source=<tree> -Dvirgl_gl=true -Dc_link_args=-rdynamic` in `gpu-server/` with `PKG_CONFIG_PATH` at epoxy and `ninja gpud-host`; Mesa 26.2.0 with the two conformance patches, `-Dgallium-drivers=virgl -Dllvm=disabled -Dplatforms= -Dglx=disabled -Degl=enabled -Dgles2=enabled -Dgbm=disabled -Dglvnd=disabled`, which needs meson >= 1.4 and bison, flex and m4; then `tests/vrend-wait/run.py --gpud ... --virgl-sysroot ... --extra-ld <epoxy lib dir> [--mode control] [--tsan]`. Not covered: the allocation RADV makes in the BL4 stall (a texture in a console GL context under `virgl_lock`) is not what the layer pauses (a 2 MiB allocation of a new context's first calls), and lavapipe is not RADV; the argument that the release point is as safe as a draw's is now backed by this run and by TSAN, not by a console run.

## Why the balloon never carried the GPU: the chain traced against every boot of the collector log (2026-12-19)

The collector log has 96 boots (`RADV device-local target` lines); the launcher's split is `guest RAM + target = 10560 MiB` on every one.  `gpud balloon policy` lines exist only from boot ~79 on, `direct alloc` failures and `balloon gave up` from the 3.9 GiB boots.  By split (all boots of that split):

| guest / device-local target | boots | direct-alloc failures (>= 16 MiB) | policy asked / core kept / guest held (max) | lent (max) | what it was |
|---|---|---|---|---|---|
| 2880 / 7680 | 33 | 0 | no policy lines yet | - | the pool covers the game |
| 3904 / 6656 | 22 | 78 (11) | 1224 / **544** / **0** MiB, 64 x `balloon gave up ... target 0` | 0 | the core's guards refused the raise at the guest's pressure: kept <= 544, the guest never inflated |
| 4928 / 5632 | 22 | 262 (20) | 1135 / 1135 / 1135 MiB | 59 MiB | **the only split where the balloon moved**: the guest had free memory and page cache; BL4 runs here |
| 5952 / 4608 | 10 | 53 (9) | 544 / 544 / 272 MiB | 0 | policy asked its standing reserve only (no allocation had failed yet), the guest gave 272 MiB at most |
| 6976 / 3584, 8000 / 2560 | 1 + 1 | 2 + 8 | 544 / 544 / 0 | 0 | too few boots; failures with a standing reserve of 544 MiB |
| 10048 / 512 | 2 | 175 (87) | 1222 / 1222 / 1100 MiB | 134 MiB | the balloon inflated 1.1 GiB and lent 134 MiB while 87 buffers of >= 16 MiB failed: the demand outran what the policy / allocator took |

The links, in order from a failed allocation to the crash: (1) RADV recorded the demand and waited 3 s (now 12 s, Mesa 0131); (2) gpud's policy read it at its next 250 ms tick (now 10 ms slices, a poll within 50 ms, Mesa 0137); (3) a clamped raise backed the policy off for up to 80 s and a
demand did not override it (fixed: ps5_balloon_policy.h); (4) the core refused or kept 0 (hold, ceiling, raise guard, soft pressure, refault rate, the inflation give-up: STARVED, lkl-freebsd 140e2d3476); (5) the guest driver took pages with `__GFP_NORETRY`, one reclaim pass and a 200 ms sleep (GTT mode, 3a5ac64d90); (6) the heap and budget the game saw
held only what was already inflated (Mesa 0138, 0139); (7) an unpaced starved raise of a guest that had little to give let the driver take every free page and kthreadd's order-3 allocation invoked the OOM killer (found by the VM end-to-end test; the core now paces a starved
raise by MemAvailable + free swap above a floor).  Not a balloon event: the UE crash dumps (`CrashContext.runtime-xml`, the two newest, 02:32 and 02:54, both at a 3.9 GiB guest) are UE's own hang watchdog (`Hang detected on GameThread`, `GameThread timed out waiting for RenderThread after 120.00 seconds`):
BL4 was stalled and UE killed it.  The newest boot (5.8 GiB guest) stalled too, with no allocation failure at all, after the first lazy-backing kernel's GL context was quarantined (lkl-freebsd 57f1d1604b fixes that); I did not find what stalled the game in the boots that did not have that.

**End-to-end test** (`scripts/core-balloon-gpu.py` in lkl-freebsd, `lklctl balloon gpu-e2e`, tools/lklctl/balloon_gpu_e2e.c): the real core balloon device (the test owner of the PS5 one), the real guest Linux with the GTT driver in the LKL VM on a native FreeBSD slot, and THIS directory's shipped logic: `ps5_balloon_policy.h`
(policy), `ps5_balloon_gpud.h` (the TARGET / STARVED glue and the nap gpud.c uses), `ps5_balloon_heap.h` (RADV's take / map / retire) and `radv_ps5_placement.h` (RADV's placement order and bounded wait, taken from the patched Mesa tree by `scripts/balloon-gpu-e2e-headers.py`), over a mock direct pool
that runs dry and a mock SDK map.  The guest is under memory pressure (a fixture hog).  Control (the STARVED flag off, gpud before the fix): 4 of 6 buffers refused, the core kept 64 MiB of the 1292 MiB asked.  Then every split of the table above, scaled to the VM's RAM, with the same acceptance as the reference 5/6 split.
Mocked, so not claimed: the console's direct pool and SDK maps, gpud.c's own thread (its loop body is the shared header), RADV's VA bookkeeping around the shared take / map code.

## The Spotify freeze of 2026-12-19: one GL context in a sync wait held the renderer lock for 13.7 s (collector pf95b, pf199 / pf249, session of 41 minutes, log 2650-2666 s)

The user's report: Spotify freezes the whole UI and the app is closed from the console's menu.  Not a crash [INFERENCE: every session of the log that ends in `sysevent overlaid=1` then
`background=1` and `WATCHDOG heartbeat>1s phase=videoout_idle_flip` is the app being closed from the menu: the main thread is in VideoOut while the system takes the app away; no fatal line precedes the last two].  What
froze before that, in this session: `fe: gpuq sub` stops at 675606 at 2651 s (nothing submitted for 15 s, nothing in flight, `cp_stat=0`, `rb0_rptr` still); the guest's presented
frames fall from 805 to 66 per 15 s and KWin's submits from 3600 to 317; `vgpu fences live=13 oldest_ms=15350 flip_live=1` (the guest's fences wait on the host); `gpud stall-sample
virgl_lock held_ms=3666, 8716, 13762 waiting=2 holder=worker fd=168 ctx=210 cmd=24 phase=3` with the holder in libkernel's condition wait under libvulkan (`f1=libvulkan.so.1+0x36846a ...
libgallium+0x8b7d55`): Zink waiting in RADV's sync wait (`radv_ps5_sync_wait_many`: its two blocking places are `cnd_timedwait` of 1 ms, "a signal still has to be submitted", and
`radv_ps5_queue_wait_seq`; the first has no bound).  No Venus alias was live (`linear shared_live=0`), no balloon wait (no `balloon` line, `radv devices=2` steady), no GL error.  The
thread that holds `virgl_lock` cannot be a sampler artifact: the other worker (ctx 5) is in the fair lock's wait for the same 13.7 s.  Earlier sessions show the same family (13.3 s in
libvulkan, session 92; 24 s, session 42) and, before the vrend fixes, `eglMakeCurrent` holders of minutes.

Not the same freeze: the two other sessions of the log with `vgpu fences emitted` jumping from 400 to 13 000 a second (sessions 110 and 111) start within seconds of a vkcube run of the
vkcube investigation of the same evening (a guest process emitting fenced commands in a loop while KWin presents nothing: `gpipe pump writ=0`); no other session has the signature.

Fix: Mesa 0144 (`deps/mesa/README.md`): a sync wait of 20 ms and more lets go of the renderer lock through the balloon wait's hooks.  Gpud logs the releases and the refusals
(`gpud renderer-wait:`), RADV says what a wait of 2 s waits for.  What the next log must show after a freeze: `radv/ps5: a wait on 1 sync(s) has lasted ... a signal has not been
submitted ...` (the cause: a signal nobody submits, with the lock `let go`), no `stall-sample virgl_lock held_ms>5000`, KWin's submits continuing.  If a `lock kept` line comes with it,
the path did not allow the release (`virgl_unlock_armed` / vrend's conditions) and the lock is still held.

## The second freeze family: a declined import quarantined KWin's context (collector pf95b, the two sessions with `vgpu fences emitted` 400 -> 13 000 a second, 2026-12-19/20)

Cause: vrend declined a client's 500x500 B10G10R10X2 (format 233) dmabuf (`PIPE_RESOURCE_SET_TYPE`, `SUBMIT_STATUS` errno 45, gpud `virgl submit2 rejected ... renderer_rc=45`) once per frame; four in a
row were counted by the core as four consecutive renderer errors and quarantined KWin's context 2 until CTX_DESTROY (`gpu virgl renderer quarantined id=2 consecutive=4 last_status=45`, every later
submit answered 0x1205 `renderer-quarantined`).  KWin then retried TRANSFER_FROM_HOST_3D (0x206, gpud `TRANSFER_GET` 176 000-206 000 per 15 s against 60, `fences answered=191 493`, max_ctx=2) with
nothing presented (`gpipe pump writ=0`).  The core now treats errno 45 as a DECLINE (lkl-freebsd 4f51377dd9: logged `gpu virgl renderer declined`, never counted; four EINVAL-type errors still
quarantine).  Quarantines of the other kind (EINVAL, 12 in the log) are older sessions' and unchanged.

## Spotify's video, what the collector log and the guest's read-only data say (2026-12-20)

Not diagnosed.  What was checked, and found clean, in the 41-minute Spotify session (pf199, session 108): no `submit2 rejected`, `first refusal`, `submit error`, `renderer quarantined`, no failed Venus
blob (`fail=0` everywhere), `guest-gpu err=2` for the whole session (two kworker errors at boot: command 0x104, `why=none`), no `virtio_gpu` kernel error during playback in the guest's journal
(boots -5 to -3 hold none from Spotify's boots; the `kwin_wayland ... stream-rejected` lines are the vkcube imports of the other sessions), `linear shared_live=0` (no Venus alias), Spotify's four
GL contexts (id 22, 23, 18 and one 4 s Venus context at 231 s that is the probe) create 700-900 resources per 15 s (about 50 a second: a new texture and staging buffer per video frame) and
`COPY_TRANSFER3D` of 1.7 ms average, all answered.  Spotify's own `chrome_debug.log` (flatpak data dir) holds one line: `PipelineStatus::DEMUXER_ERROR_NO_SUPPORTED_STREAMS` (media/filters/
ffmpeg_demuxer.cc), the Steam webhelper logs `ffmpeg_common.cc: Unsupported pixel format: -1` in three of the boots: Chromium's own media pipeline reports a stream it cannot demux; a
video that never reaches the GPU would show only its preview.  [INFERENCE: not shown that this is the video the user means.]  The flatpak (`com.spotify.Client`, runtime 25.08, Mesa 26.2.8) lists
`org.freedesktop.Platform.codecs-extra` 25.08-extra and `org.chromium.Chromium.Codecs`; no ffmpeg-full extension.

Host check of the upload path that a video takes (what a failing allocation or a wrong stride would corrupt): `tests/vrend-video/run.py` (`client.c`): Mesa 26.2.0's virgl driver (the two
conformance patches) -> gpud-host (every `core/patches` patch, vrend on Zink over lavapipe): I420 and NV12 planes (R8, RG8) and RGBA8, BGRA8, RGB565, R16 frames at 8 frame sizes (odd chroma,
widths that are not multiples of 4, 1920x1080) under ROW_LENGTH (plain, 16- and 64-padded), alignment 1 and 4, SKIP_PIXELS/ROWS, glTexImage2D and glTexSubImage2D, from memory and from a
pixel-unpack buffer, a new texture per frame and the old one deleted, every texel read back through a shader: 144 cases x 3-40 frames, 0 mismatches; the control (one expected texel wrong) is
caught in all 144.  So the vtest path of vrend uploads and samples these frames correctly.  Not covered: the guest's virtio-gpu path (the core's resource backings, ATTACH_RUNS, staging and
COPY_TRANSFER3D, which the vtest winsys does not use), Chromium's own code, and the console's RADV.

### The guest's path: `tests/vtest-video-upload.py` (the console's gpud code and RAMMAP library, a fake core, the guest's own wire)

What the first test left out, on the code the console runs (`vtest.c` with `-DPS5WL_GPUD_INPLACE_TEST`, the real compositor RAMMAP adapter and library, `compositor/tests/rammap-fake-core.h` for the
core, guest RAM a file the client shares; the live in-place path: the console's `fe: rammap ... att=12412/...` counters show every Spotify resource attaches this way).  Each of N connections (a
Spotify GL context, a compositor) uploads frames as a guest's Mesa does: a new texture per plane and frame (R8, RG8 for NV12 chroma, RGBA8), the staging buffer a PIPE_BUFFER, both with their
guest backing attached as ATTACH_RUNS of scattered 4 KiB pages (random pages of the connection's share, the freed ones handed out first again, adjacent pages merged as the kernel's scatterlist
does), the plane written at a 16-aligned staging offset with the decoder's row stride (width, or padded to 16 / 64), one SUBMIT_CMD2 with a fence per frame (a COPY_TRANSFER3D per plane, the words
the core sends) and the wait on that fence as the core does, then the textures copied back (FROM_HOST) into a second staging buffer and compared byte for byte; `--hazard` overwrites the staging
pages the moment the fence has signalled.  7 frame sizes (odd chroma, widths that are not multiples of 4), 3 kinds, 4 connections, up to 1920x1080: 0 mismatches over thousands of planes, on
llvmpipe and on Zink/lavapipe; the control (one wrong expected texel) is caught.  So the in-place windows, ATTACH_RUNS, COPY_TRANSFER3D with a staging iov, page reuse and the fence-then-reuse order
deliver every frame intact on the gpud side.  **Not found, and not covered:** the core's half (the guest's virtio commands become these words in `core/dev/dev_gpu_virgl.inc`; the host tests with the
mock server cover it, nothing drives it against real vrend), the guest kernel, Chromium's decode (see above), RADV on the console.  No LKL VM was used: the FreeBSD slot VMs run the core against a
fake vtest peer and cannot host gpud (a Linux process with RAMMAP in its own address space).

**A real failure the test found, in the fixture only.**  About one run in four with a 1920x1080 RGBA frame (and a bare 8 MB scattered buffer) lost the tail of the plane to zeros, or the whole round
trip, or crashed gpud (`munmap_chunk(): invalid pointer`, `free()` of a pointer inside libgallium's resource destroy, a `Connection reset`): the fake core's `sceKernelMunmap` was a real `munmap`,
which leaves the window's 1 GiB as a hole until the fake OPEN/MAP use it, and the next large allocation of another thread (vrend, llvmpipe, malloc) was placed in the hole and then replaced by the
fake's `MAP_FIXED` file mapping: the texture's storage became the guest file.  Fixed by keeping the range held (`mmap(PROT_NONE, MAP_FIXED)` over it, what the core's own entry does): 0 failures in
55 runs of the shapes that failed 1 in 4 with the change tried by hand and 60 more (30 on each renderer) with the committed one.  The console cannot lose memory this way: `ps5_ram_window_open` inserts its vm entry with `vm_map_insert`, which
refuses a range anything holds (KERN_NO_SPACE = EEXIST), and `ps5wl_rammap.c` never uses a window the core refused with EEXIST again (line 365 ff.).  [INFERENCE: nothing on the console was observed.]

### `gpud res create|attach|unref|xfer`: what the guest did with its resources, bounded (`vtest/gpud_res_trace.h`)

On in every build next to the census (`PS5WL_GPUD_RES_TRACE=0` turns it off): one line per event, a token bucket per connection and kind of line (32 lines at once, then 4 a second, the dropped count
in `skipped=` of the next line of the kind): `gpud res create id= serial= target= fmt= WxHxD levels= layers= bind= flags= samples= ctx= name=` (after publication), `attach id= serial= runs= bytes= us=`
(the ATTACH_RUNS that completes the backing, with the time the call took), `unref id= serial= fmt= WxHxD age_ms= backing_bytes=` (the last reference gone), and the transfers, in three classes of
a SUBMIT_CMD2 stream, each with its own bucket and up to 4 a batch: `xfer class=copy` (COPY_TRANSFER3D), `class=tex` (TRANSFER3D of a texture, a mip level or a buffer of 4096 bytes and more),
`class=buf` (the small 1-D buffer writes: vertex and uniform data, a dozen a batch), `op=COPY_TRANSFER3D|TRANSFER3D res= to-host|from-host lvl= box=x,y,z+WxHxD stride= layer_stride= src= off=
flags= batch_words=`; and the core's own transfers (the guest's TRANSFER_TO_HOST_3D / FROM_HOST_3D as vtest PUT/GET): `xfer op=VTEST_PUT|VTEST_GET res= lvl= box= stride= layer_stride= bytes=` (the
stream is walked only while a bucket has a token, before the renderer lock).  The first version printed the first four transfers of a batch in one bucket, which on the first live session (pf209)
showed only the hoisted 1-D buffer writes of Spotify's GL context and none of its video transfers.  `id=` is the guest's resource id (the kernel recycles the lowest free one), `serial=` the
creation order, never reused: they join with `guest-res`, `res-shape`, the refusal lines and the core's counters.  `ctx=` of a create/attach/unref line is the connection that made the call (the
core's anchor), of an xfer line the submitting guest context's gpud id, which is not the guest's own context id (Spotify's guest ctx 22 was gpud ctx 52 in pf209): match by the time of the
`gpu ctx create` line.  To match a session: take the `create` lines made while the video plays (the formats, sizes and bind flags of the textures that are new every frame), the `xfer` lines of
the same ids (the staging offsets and strides the guest used, `COPY_TRANSFER3D` flags), and the `attach` runs/us.  Host test: `tests/vtest-res-trace.c` (the bucket, the decode and the classes,
11 mutants killed) and the checks at the end of `tests/vtest-video-upload.py` (every kind present, the transfers decoded as sent, each bucket within its rate).

**What the first live log (pf209) showed of Spotify's video.**  Its GL context is gpud ctx 52; no refusal, quarantine or rejected submit.  The textures new every second or so are `fmt=8`
(VIRGL_FORMAT_R10G10B10A2_UNORM) 426x320 and 480x360, `bind=0x14000a` (render target | sampler | scanout | shared), in bursts of six with a 1x1 sibling each, alive 3 to 10 s, their backing attached
in full (573440 / 737280 bytes, 56 to 180 runs, one page a run at worst); 161 of the 463 sampled textures are created with a one-page backing (4096 bytes) for a larger size (`bytes < w*h*bpp`;
[INFERENCE] GPU-only textures that the guest never maps).  `tests/vtest-video-upload.py --only 426x320:rgb10` (that format and bind) round-trips bit-exact on llvmpipe and Zink/lavapipe.

**The one-page backings are by design, not a short allocation** (pf209 log, checked against Mesa's source).  Every one of the 201 textures with more than a page of data whose attach is in the sample
was attached either in full (the 50 with the SHARED bind bit, 0x100000: the video frames, the scanout buffers) or with exactly one run of exactly 4096 bytes (all 201 others, none SHARED, 18 of
them with mip levels); no texture was attached partially, nothing in between.  That is Mesa's `virgl_resource_create_front`: when the host can copy transfers in both directions and the texture
is not SHARED (`virgl_can_copy_transfer_from_host`), `use_staging` is set and `alloc_size = 1` ("alloc minimum size of bo. This size is not passed to the host"): every upload and read-back of
such a texture goes through a staging PIPE_BUFFER (COPY_TRANSFER3D), the texture's own backing is never read or written, and the kernel rounds the 1 byte up to one page [INFERENCE: the guest
kernel's virtio_gpu was not read; one page per run of exactly 4096 bytes is what the log shows].  A failed allocation is not silent on our side of it: the core's `virgl_backing` refuses a bad
entry list and a refused ATTACH_RUNS with VGPU_RESP_ERR_* (`virgl_backing_refused`, the `gpu virgl runs refused` line) and sends every entry the kernel gave it (`vt_virgl_backing_runs`, chunks of the
same total); the pf209 session has none of those lines and `guest-gpu` `err=0 malformed=0` at its end.  A transfer that names more than the backing is refused twice: the core
(`virgl_layout_ok`: `last > backing_bytes - offset`) and vrend (`check_iov_bounds`: EINVAL, `TRANSFER_IOV_BOUNDS` context error), and GL storage is host memory, never the guest window, so
sampling cannot read past it (GL_AMD_pinned_memory is used only for coherent/persistent *buffers*).  `tests/vtest-video-upload.py` now gives the textures Mesa's backing (one page; the
SHARED rgb10 frames in full) and ends with `short_backing`: a 256x256 RGBA TRANSFER3D to and from the host of a 4096-byte backing, with a sentinel in 2 MiB of guest memory around it, is
refused with status 22 both ways and the sentinel is untouched; with `check_iov_bounds` disabled the FROM_HOST case is accepted and the test fails.  The `create` lines are logged by the core's
anchor connection (`ctx=2`), so which guest context made a texture is not in the log; by time, 154 of the 201 short ones were created while Spotify played and 47 at other times.

## Why a GL read-back took 8 ms on the console, and the two changes that cut it (2026-12-20; Mesa 0145 and 0146)

**The log.** The HL2 loads of the live collector log (compositor uptime 458-474 s and 639-655 s of the pf213 session, ctx 57 = `hl2_linux`): `gpud submit-trace type` per 15 s window `COPY_TRANSFER3D n=10634 total 12.1 s`,
`zink_read_map n=1412 avg 8,109 us`, `zink_finish n=1412 avg 4,190 us`, `vkWaitSemaphores n=2823 avg 3,983 us max 7,851 us` (11.2 s), `vkQueueSubmit n=2999`, `zink_flush n=6145`; the GPU idle (`DRAW_VBO` 0.5 s of the
15 s).  The same ~4 ms average and ~6.9 ms ceiling hold in every window (428 s: n=302 avg 3,858; 444 s: 3,970; 655 s: 3,932).  The guest's sampled `gpud res xfer` lines show the pattern: a 1x1x1 texel
`to-host` then `from-host` (`COPY_TRANSFER3D`, one mip after another).  Each read-back is therefore **two waits for the GPU, ~4 ms each** (2823 = 2 x 1412 minus one; `vkQueueSubmit` 2999 = 2 x 1412 + 175).

**Why two.** `zink_image_map` (a READ of an image that is not linear and host visible) first `zink_resource_usage_wait`s for an unflushed write ("force multi-context sync"), then copies into a staging buffer, then
`zink_fence_wait`s.  A write in the context's OWN open batch is unflushed too, so the first wait flushed that batch and waited for the GPU, and the copy then needed a second submission and a second wait.
Stock Zink does this everywhere; on RADV desktop a submission is tens of microseconds and nobody sees it.  Mesa 0146: the wait is only for a write another context has not flushed; a same-context write
is followed by the copy in the same batch and one flush and wait.

**Why 4 ms.** The GPU was idle.  0091 made the RADV kick thread make its suspend point once every 6 ms (`RADV_PS5_KICK_INTERVAL_NS`), at once only for a sync-fd export or a drained queue; the console may start a
submission up to a refresh late unless a suspend point follows it.  A CPU thread blocked in `vkWaitSemaphores` is neither, so it waited for the cadence (6 ms minus the time since the last suspend point).
The beacon's `gpuq` line says so: `kickwhy=urgent/idle/timed` over 452.4 -> 464.5 s moved +2 / +261 / **+1,838** (87 % timed) for ~2,260 waits.  Mesa 0145: `radv_ps5_queue_wait_seq` (every CPU wait on the
queue) asks for the next suspend point at once when it begins to block and again when the GPU completed something while it still waits.

**Tests (kvmhost, host only).**  `deps/mesa/tests/radv-wait-kick.py`: the real wait function and the real kick thread (cut out of the patched winsys) over a model of the console in which a submission runs at the
suspend point that follows it or a refresh later: 60 read-backs wait 5.27 ms on average without the hint, 0.36 ms with it; four mutants killed.  The model is 0091's premise, not a measurement of the console.
`gpu-server/tests/zink-readback` (the real Zink 26.2.0 over lavapipe, a Vulkan layer that logs every `vkQueueSubmit` and gives each 4 ms): a client that clears a texture and reads a texel back, 100 times:
**stock Zink 2.00 submissions per read-back (mean 8.5 ms; 16.4 ms beside a context that keeps the queue busy), with 0146 1.00 (4.3 ms; 8.2 ms)**, every texel right.  Build (nothing of it is in the tree): meson >= 1.4,
Mesa 26.2.0 `-Dgallium-drivers=zink -Dvulkan-drivers= -Dllvm=disabled -Dplatforms= -Dglx=disabled -Degl=enabled -Dgles2=enabled -Dglvnd=enabled` with libglvnd's headers and a libglvnd.pc (the system's libEGL /
libGL dispatch to it through `__EGL_VENDOR_LIBRARY_FILENAMES`, which is how epoxy's GL 1.0-1.2 lookups reach the same Mesa); `tests/zink-readback/run.py --mesa-prefix <install> --expect-submits 1`.
Not covered, and why: the vtest winsys of gpud's dialect has no encoded transfers, so a guest cannot put a write and a read-back in one `SUBMIT_CMD2` the way the console's guest does (`COPY_TRANSFER3D`); the
Mesa client's draw is flushed by the submit's fence before its `TRANSFER_GET`.  The Zink test therefore calls Zink directly.  Console proof is the next load's `submit-trace`: `vkWaitSemaphores n` per `zink_read_map`
1, `avg_us` well under 4,000, `zink_read_map` total per 15 s, and `kickwhy` urgent up / timed down in the load windows.

**Not changed (and why).**  The read-back still holds gpud's renderer lock while it waits (`virgl-lock busy_permille=821` in the 458 s window: the whole `submit` stage is under it, `SUBMIT_CMD2 submit` avg 8 ms);
Mesa 0144 lets go only after 20 ms.  With one short wait per read-back the hold is the read-back's own GPU time; if the next log still shows `lockq` waits of other contexts behind read-backs, lowering that
threshold for read-backs is the next step.

**The stall this was: the pf216 session that ended at the PS5 dash (2026-12-20, launcher pf216, frontend pf267 = before 0145/0146).**  The guest's own watchdog and the core's frame watchdog fired 29 times in that session (20 `ps5: frame-stall ... stage=RECV` with `pending_flush=1 writers=1 infl_idx=-1`, 9 `virtgpu-fence-stall`), from 2794 s, steadily from 2891 s: a scanout flip fence (the
guest's flip fence context, e.g. fence 65224) whose RESOURCE_FLUSH waits in `sc_wait_writers` for the ring-0 fence of the writer, ctx 2 (the desktop's GL context [INFERENCE: KWin; the log names no process]).  Its `SUBMIT_3D` was not slow on the GPU: `gpipe cmd-slow type=0x207 ctx=2` shows 0.5 s to 2.1 s, all of it in the fence stage (2,092,119 us of 2,098,475
at 3034.8 s).  The renderer was serialised behind HL2's texture read-backs: in the 15 s windows at 3010 s and 3025 s the gpud renderer lock was busy 908 and 947 permille (`virgl-lock busy_permille`, hold p95 16 ms), `SUBMIT_CMD2` wall p50 8.2 ms with the `submit` stage p50 8,192 us, and the 3025 s window holds
`COPY_TRANSFER3D n=5082 total 13.77 s`, `zink_read_map n=1705 avg 7,971 us`, `zink_finish n=1705 avg 4,150 us`, `vkWaitSemaphores n=3410 avg 3,918 us` (DRAW_VBO 0.6 s).  Everything else queued behind that: retirements (`gpu retire kind=owner total=2075/4197 ms avg/max` at 2980 s, `gpu retire proof still waiting ... waited_ms=5000` for
about 50 resources at 3002 s), RESOURCE_UNREF answers of 4.2 s to 8.5 s (`cmd-slow type=0x102`), and the frame fences.  That is the premise of 0145/0146, measured at its worst.  The same session then died of an unrelated guest bug: the watchdog's `sched_show_task` of the ctrlq worker read address 8 (the guest kernel's
`copy_from_kernel_nofault` has no fixup; core commit 418b26a65, kernel pf156), which is the only reason the stall ended the session.

**Console check of 0145/0146 (pf217, frontend pf270, same collector log, 3507-3778 s, no HL2 load in it yet).**  `vkWaitSemaphores avg_us` 4-105 (3,918 before), `zink_read_map avg_us` 84-283 (7,971), `kickwhy` urgent 21,079 of 42,023 kicks (3,306 of 35,564 before), `virgl-lock busy_permille=87` in a 15 s window with normal desktop load, and no
stall line.  This is not yet the HL2 proof: the next HL2 load must show `virgl-lock busy_permille` well under the 821-947 of these windows and no `frame-stall`; if it still shows `lockq` waits of other contexts behind read-backs, the 20 ms threshold of 0144 for read-backs is the next change (see "Not changed").

## A guest texture the host could not allocate was created anyway (2026-12-20; vrend patch 0178, Mesa 0147, `vtest/gpud_res_watch.h`)

**What the log of the pf197-pf213 sessions holds.**  `radv/ps5: BO allocation failed: size=N ... sceKernelAllocateDirectMemory(N bytes) failed: 0x80020023 (pool 12280922112 bytes)` and `zink: couldn't allocate memory: heap=H size=N`
(about 115 and 110 lines: 33423360-byte 4K images, 1966080 bytes, and 622592 bytes, the size of a 426x320 R10G10B10A2 image with its DCC metadata), each followed by `gpud scanout prepare res=R not pool backed:
interop_rc=8 written=0` (10 times in the whole log: MESA_GLINTEROP_INVALID_OBJECT, a GL texture that has no storage) and then the resource's `RESOURCE_CREATE_GLOBAL` answered with success.  Zink answers a failed
VkImage / VkDeviceMemory allocation with GL_OUT_OF_MEMORY on `glTexStorage2D` and nothing else; `vrend_resource_alloc_texture` never read the GL error, so the texture name stayed without storage, the resource was
published and the guest attached backing to it, uploaded into it, rendered into it and sampled it.  That is the user's diagnosis (an allocation fails and a bad texture is used) as far as the log shows it
happening: for ten resources of other shapes.  **Not shown: that it happened to Spotify's video.**  In the pf209 Spotify burst (5463.8-5464.0 s; six `426x320 fmt=8 bind=0x14000a` textures with a 1x1 sibling each,
then six `480x360` 3.8 s later) every texture has `interop_rc=0 written=104` and no `BO allocation failed` or `couldn't allocate memory` line lies within a minute of it.

**Changed.**  vrend (patch 0178): the GL error queue is emptied before `vrend_resource_alloc_texture` / `vrend_create_buffer` allocate and read after; an error deletes the GL object, logs one `vrend: texture storage
allocation of a resource failed, GL error 0x505 (+N more): target format WxHxD levels layers samples bind` line, and the create fails (ENOMEM for GL_OUT_OF_MEMORY, else EINVAL; `vrend_renderer_resource_create_rc`
carries the errno through `virgl_renderer_prepare_resource`).  gpud answers the CREATE with it and logs `gpud res create REFUSED id= errno= (#n) target= fmt= WxHxD ...` (the first 64, then each power of two); the core
turns ENOMEM into VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY for the guest (`virgl_create`), so the guest's Mesa gets a failed resource create instead of a texture.  A texture upload that raised a GL error (the upload did not
happen) and a `glTextureView` of a surface or sampler view that raised one (the view has no storage) are logged, bounded, with the formats: `vrend: texture upload failed ...`, `vrend: texture view for a surface|sampler
view failed ...`; they do not fail the guest's stream (that would kill its GL context for one tile of a frame).  Zink (Mesa 0147): the two silent returns of an image create (no supported configuration, no external
handle type) say why, and every failed create ends in `zink: resource create failed (#n): target format WxHxD levels layers samples bind usage flags`, which ties the allocation errors above it to the resource.

**Test (kvmhost, host only).**  `tests/vtest-create-oom.py build/gpud-host` (a `-Dvirgl_gl=true` host build; llvmpipe): a 2048x2048x2048 RGBA32F 3-D texture is refused with ENOMEM twice, its id is free, the next create succeeds,
gpud and vrend each say so; with patch 0178 reversed the create answers 0 and the test fails 5 of 8 checks.

**`gpud res watch`: what Spotify's GL context does with its video textures, from its own stream (`vtest/gpud_res_watch.h`).**  A 2-D R10G10B10A2 texture created with the SCANOUT bind (Spotify's video frames and their 1x1
probes; nothing else of the desktop is that shape in the log) is *watched*: its create/attach/unref lines go to a bucket of their own (400 lines at once, then 10 a second; `watch=1`) and every SUBMIT_CMD2 stream is walked
while one is alive.  The views made of it (`CREATE_OBJECT` SURFACE / SAMPLER_VIEW with the view's format, level, layers or swizzle), the framebuffer that renders into it (`SET_FRAMEBUFFER_STATE`), the `CLEAR` and `DRAW_VBO`
against that framebuffer, the `SET_SAMPLER_VIEWS` that sample it, and the BLIT, RESOURCE_COPY_REGION, RESOURCE_INLINE_WRITE, CLEAR_TEXTURE, TRANSFER3D and COPY_TRANSFER3D that name it are printed in stream order, one
`gpud res watch ctx= name= batch_words= events=N: mk-view h= res= fmt= ... fb=R clear>R ... draw>R xN sample h= res= stage= slot= copy-xfer dst=R src=S box=... rm-surface ...` line per batch that did any of it (at most 24
events a line).  `ctx=` is the submitting guest context's gpud id.  Host test: `tests/vtest-res-watch.c` (four mutants killed); `tests/vtest-video-upload.py` counts the watched lines against their own bucket.  To read a
session: take the first `create ... watch=1` of a video, then the `gpud res watch` lines that name its `res=`: what was made of it (a view in a format other than 8 is the first suspect), whether anything rendered into it or
copied into it before it was sampled, and whether a `vrend: texture view ... failed`, `texture upload failed` or `zink: ... failed` line lies between.

**What the first session with these lines showed (pf217 / frontend pf270, kernel pf155; Spotify played from compositor uptime 3639 s).**  No `REFUSED`, no `vrend: ...failed`, no `zink: resource create failed`, no `BO allocation
failed`: **Spotify's video textures are allocated; nothing fails**.  Of the 555 `gpud res watch` lines of the session every one is from ONE connection (ctx=62, the creator: each `create` is followed within 1 ms by its
`watch-attach ctx=62 refs=2`) and every one is a `mk-view` (a sampler view of the texture, format 8 | target 2<<24, swizzle 0x688), a `sample` (SET_SAMPLER_VIEWS, stage 1 = fragment, slot 0) or an `rm-view`.  The six
480x360 textures (737280 bytes = 2048-byte rows, attached whole as 4 to 179 runs) are sampled round-robin by that context at ~60 a second.  **No batch of any connection renders into one (no `fb=`, `clear>`, `draw>`), copies into one (no
`xfer`, `copy-xfer`, `blit`, `copy-region`, `inline-write`) or transfers to one**, and the core's own transfers (`submit-trace` / `phase-hist`: TRANSFER_PUT n=1-2 per 15 s, all of them other textures) never name them either.  The
host texture is therefore never written after `glTexStorage`: the guest fills the frames through the dma-buf mapping (Chromium's zero-copy video: the media process maps the GpuMemoryBuffer's dma-buf with mmap, brackets the CPU
writes with DMA_BUF_IOCTL_SYNC, the GPU process samples the texture) and nothing tells the host.  A virgl texture's host copy changes only by TRANSFER_TO_HOST, and the guest kernel's virtio-gpu dma-buf had no `end_cpu_access`.
[INFERENCE: that Chromium's media process is what writes the frames and uses DMA_BUF_IOCTL_SYNC; the stream and transfer facts above are the log's.]  Fix (lkl-freebsd `virtgpu_prime.c`): the end of a write bracket
sends one TRANSFER_TO_HOST_3D of the whole texture (SHARED plain 2-D virgl textures only, the stride its pages have, the creating context), `ps5: virtio-gpu dma-buf cpu write pushed to the host: res= WxH stride= ctx= (#n)` in
the guest console log; on the host the transfer is a `gpud res xfer op=VTEST_PUT res=<watched> ... watch=1` line (the watch bucket now takes the core's PUT/GET of watched textures too).  If those lines do not appear while Spotify
plays, the frames are written without the SYNC bracket and the next step is the guest's mmap path itself.

**pf220 (kernel pf158): the push works and the picture was sheared.**  The `cpu write pushed` and `VTEST_PUT res=<watched> ... watch=1` lines appear for every frame (480x360, ~30 a second, six textures in rotation, no refusal).  The video rendered
"like a VHS with the tracking off".  The first push used stride = size / height = 2048 (737280 / 360).  Mesa's guest pitch is TIGHT: `virgl_drm_winsys_resource_create` passes `createcmd.stride = width * blocksize` (1920),
`virgl_resource_layout` gives GBM, and so Chromium, the same 1920, and the 737280-byte size is only `virgl_resource_shared_tex_size`'s estimate for a pitch aligned to 256 (2048 * 360).  Writer 1920, reader 2048: every row
128 bytes (32 texels) further along, a shear.  Fix (lkl-freebsd `virtgpu_object.c`): the push's stride is `drm_virtgpu_resource_create.stride` (the 1920); size / height is only the fallback; the guest logs
`ps5: virtio-gpu shared texture: WxH ... size= stride(user space)= stride(used)=` for each SHARED 2-D texture it creates, so the next session shows both numbers.  The host hops need no change: gpud's `VTEST_PUT` carries the
stride, vrend's upload uses GL_UNPACK_ROW_LENGTH = stride / 4 (480) with the texture's own 480x360.
[INFERENCE: the Mesa facts are read from the 26.2.0 sources in the cache; the guest runs 26.3.2.  The user's description, rows smeared like a mistracked tape, is what a pitch mismatch looks like; the log line above confirms or refutes the 1920.]

## GL shader compiles, links and deletes on worker threads; the program binary cache that lost most of what it saved (2026-12-20; vrend patch 0177, `tests/vrend-async/`)

**What the log shows.**  The `gpud vtest slow-submit` lines of the pf209 boots (launcher pf209, frontend pf260, one build over many boots; collector log lines 56.8 M-61.9 M): 109 submits over the slow-request threshold, 70 of them 400 ms or longer, and **62 of those 70
had links in them** (`links=N/ms`).  Summed over the 109: 81.3 s of submit wall time, of which 21.1 s in `glLinkProgram`, 6.7 s in `glCompileShader` and **47.4 s inside draws** (a `DRAW_VBO` is where Zink builds the pipeline of a program it has not drawn with: `slow_draws`
47.1 s).  A typical HL2 load submit: `wall_ms=2072 shaders=26/87 links=12/301 draws=214/1521 slow_draws=12/1517` (12 new programs: ~25 ms of GLSL link and ~125 ms of Zink pipeline each).  The same lines carry the caches: vrend's program binaries 50 hits to 384 misses, Zink's pipeline caches 204 to 819,
RADV's 254 to 653 (a sample of the slow submits, so biased towards misses).  The renderer lock was not the holder here (`lock_refusals=0` in all 109 lines; 13 of them lent nothing, the other 96 lent it 1 to 520 times): 0056 compiled and linked on a private context with the lock let go, and 0081 lends it for a draw.  What was left is **the guest
context's own stream**: a `glLinkProgram` is a `VIRGL_CCMD_LINK_SHADER` inside a SUBMIT_CMD2, vrend ran it in place, and every command behind it in that context's stream (the next draws, the fence the frame waits for) waited for it.

**What 0177 does.**  Every GL shader compile, program link (graphics, separable stages, compute) and delete is a job (`struct vrend_gl_job`, a future) for three worker threads, each with its own surfaceless share-group context current for its life; the owner queues it and goes on.  The owner makes what has to be made
on its own context (a shader's GL name, a program's attachments and link-time bindings, a pipeline object) and the worker does the parse, the compile, the link and, on the console, the binary-cache load or save.
A **draw or dispatch that selects a program whose link is still running waits for that program's jobs and no others** (`vrend_program_finish`: one wait for the link, a separable program's stage links and the compiles; the jobs not yet started go to the front of the queue behind the ones they need), with the renderer lock let go for the wait where the owner may lend it
(`vrend_native_begin`), so no other context and no draw with another program waits behind it.  `VIRGL_CCMD_LINK_SHADER` only queues: the program the guest links is compiling while its stream goes on drawing with the programs it has, and its own first draw finds it done.  Deleting a GL shader or program also waits inside
Mesa and Zink for their background compiles (`DESTROY_OBJECT` of 0.4-5 s in the same log): a delete is a job after the jobs that still use the object, and takes over the GLSL a compile may still be reading.  Jobs are FIFO; a link lists its compiles, a delete the jobs it frees after, and all of them were queued before it.  If no worker can be made the caller runs the job itself
(`inline=` in the totals).  The workers rely on the owner's GL calls having taken effect when made (the compositor runs Mesa with `mesa_glthread=false`; with the glthread a worker would link a program whose `glAttachShader` was still queued: the first test run found exactly that).
Not changed: the draw that is the first with a program still builds its Zink pipeline in the draw (from the libraries Zink's `link_shader` precompile makes on its own threads, so the link job starts that compile early); the shader blitter's tiny programs (they compile in the blit that needs them, in its own lane); the Venus path (vkr 0170 did that).

**What the console log will show** (all `gpud vrend: gl-jobs ...` or `gpud vrend: error #n`, written by vrend itself with `ps5log`; the first build, pf277, wrote them through the virgl log callback and none ever reached the collector, although the draw thread was in `vrend_gl_jobs_wait` 4.9 s in a stack sample: `vkr_ps5_log` says why, the INFO messages of that callback never reach the console log, and the callback's ERROR forwarding of `vtest.c` that I had added went away with it): `slow compile|link|delete id= ms=` for a job of 250 ms or more (the first 32, then one in 8), `wait ctx= ms= lent=` for a draw that waited 50 ms or more for its program (`lent=1`: the renderer lock was let go), and every 30 s and at exit
`total workers= queued= compile=n/ms link=n/ms delete=n/ms max_ms= slow= waits=n/ms max_wait_ms= slow_waits= inline= binary hit= absent= rejected= saved= too_big= evicted= MiB=`; a shader that does not compile or a program that does not link logs its info log (rate limited), which no default build did before.  In `slow-submit` the `links=` and `shaders=` figures are now
the time the submit WAITED for a job.  A session without the stalls has `links=` small in the slow submits, `waits` rare and short, and the `slow ... link` lines (the worker's time) without a matching `wait`.

**The program binary cache: why it missed, what was wrong in it.**  The cache of 0071 (graphics programs, `glGetProgramBinary`) had 1024 slots addressed by 10 bits of the program's key: two programs of a slot replaced each other.  With the thousand and more programs a game links beside the desktop's, a program saved by one run was usually gone when the next run asked (a program that a run
links is saved, then evicted by the next one in its slot, and relinked: `binary_save` equals `binary_miss` in every line of the log).  That is a defect by construction; the log cannot say how much of the 11-27 % hit rate is it, because a Mesa that changed also empties the cache (the driver refuses its binaries) and the lines are the slow submits only.  The new layout is one file per key (256 directories by the key's
first byte), bounded by a size cap (768 MiB, the least recently used files go; a hit touches its file) and with a line for each cause: `absent` (no file: never saved, or evicted), `rejected` (the driver refused the file: another build's, or damaged; the file is removed) and `hit`.  The next session reads the answer from the totals line: `absent` high with a warm directory is the cap or the keys, `rejected`
high after a new frontend is the Mesa build.  **Not fixed, found:** Zink's own disk cache (the pipeline-cache blobs, and the GL program binaries' header) is keyed with the build-id of `libgallium` (`disk_cache_init`: `build_id_find_nhdr_for_addr`, `HAVE_BUILD_ID` = `dl_iterate_phdr`), so every release that rebuilds libgallium (any patch to Zink, `src/mesa`, `src/util` or NIR: 0124, 0129, 0132, 0133, 0146, 0147 in the last ten days)
starts with Zink's and vrend's caches empty; only RADV's cache has an id that survives a patch (`cache_id.py`).  Giving libgallium the same kind of id (a hash of Zink's, the GLSL front end's, NIR's and the cache's sources and flags, with the include closure `cache_id.py` already computes) is the next step for the first run of a new build; it has to cover everything that changes a serialized NIR or a SPIR-V,
or a stale binary is loaded.  The path is not the problem: `MESA_SHADER_CACHE_DIR` and `XDG_CACHE_HOME` are both `/data/inneros/native/cache` (`ps5wl.c`), the directory holds 850 MB and keeps its size across boots (`fe: shader-cache`).

**Host tests** (kvmhost: gpud-host with `-Dvirgl_gl=true` and the patches, vrend on Zink over lavapipe, Mesa 26.2.0's virgl driver with `deps/mesa/conformance-patches` as the guest, `tests/vrend-async/`; the build and the way to run it are in `run.py`'s and `binary-cache.py`'s heads).  `link_delay.c` is preloaded into gpud-host and makes the compile (600 ms) and the link (2 s) of client A's second program
take their time on whatever thread vrend calls them on; two other clients draw the whole time.  Results (the numbers are from the final run; every run's every pixel is right):

| run | B / C longest gap in the compile and in the link | A's frames with its first program during its link | A's longest gap | result |
|---|---|---|---|---|
| before 0177 (0056 only) | 5-7 ms / 6-7 ms | **0** | **2,606 ms** | FAIL (A's own stream held) |
| 0177 | 5-8 ms / 6-8 ms | 1,620 | 18 ms | PASS |
| 0177, A draws with the program at once | 5 ms / 12-17 ms | (waits) | 2,620 ms (its own wait) | PASS: only A waits, B and C do not |
| 0177, A exits 0.6 s into its link | 6-7 ms / 12-15 ms | - | - | PASS: the jobs outlive the context, gpud stays up |
| 0177, separable programs (desktop GL core, program pipelines) | 5-6 ms | 1,551 | 22 ms | PASS (baseline: A held 2,604 ms) |

Mutants (each must fail): every job on the submit path (`mutants/inline.patch`: B and C held 0.6 s and 2 s, A 2.6 s), the wait keeping the renderer lock (`lock-held`: B and C held 2 s by A's wait), the draw not waiting for its link (`no-wait`: 26,000 wrong pixels), a link not waiting for its compiles (`no-dep-wait`: `Error linking program` /
`uncompiled shader`, a client or gpud dies; killed in 3 of 3 repeated runs with the shim that does the work first and then stays in the call, in 1 of 6 before: a mutant of a timing race), the cache's old layout (`binary-slots`, 8 slots: 0 hits in run 2).  `binary-cache.py` (the programs of one run found by the next, one gpud after another over one cache directory): run 1 saves 41 and hits none, run 2
hits 41 and saves none; with a 128 KiB cap (`-DVREND_BINARY_CAP`) run 1 evicts 31 files, the directory ends at 9-12 files under the cap and run 2 still hits the recent ones.  ThreadSanitizer (gpud-host built with `-Db_sanitize=thread`, `setarch -R`): 25 reports against 20 of the build without 0177, none with an access in vrend's new code (two in `vrend_renderer_init` as before, 23 between
uninstrumented libgallium's own allocations on the worker contexts, which TSAN cannot order: Mesa's `simple_mtx` is a futex).  Not covered by a host test: the console's libc and allocator (the workers move compile allocations to other threads, the cross-thread-free question of "P-MEM"), Zink's and RADV's real compile times, the PS5 build of the cache code (`PS5WL_VREND_BINARY_CACHE` builds it on the host;
it uses `opendir`, `lstat`, `utimes`, `mkstemp` only), and any real game.  Found on the way: with `GALLIUM_THREAD=0` the host rig draws wrong pixels now and then (3-11 of 5,000 frames, also before 0177); the test runs with the threaded context on.

**The link the guest asks for ahead of the draw was not the program the draw used (vrend 0179; found with the 0177 counters `programs hook= draw= hook_used=` on the host test).**  With 0177 alone the host test said `hook=4 draw=3 hook_used=1`: of four programs the guest's `glLinkProgram` had made (`VIRGL_CCMD_LINK_SHADER`), a draw used one and made three of its own, so for three programs in four the draw selected a shader variant the link had not made, translated it, compiled it, linked a program of it and waited.  A debug build that printed which fields of `vrend_shader_key` differed said: the fragment key's `fs.prim_is_points`, which comes from the context's `prim_mode`, still the zero of `PIPE_PRIM_POINTS` when nothing has been drawn (every program linked before the first draw of a context: the load of a game), against `PIPE_PRIM_TRIANGLES` at the draw.  The translator reads nothing of the field (only `fs.coord_replace`, which already carries the point-sprite replacement), so the variants had the same GLSL.  Upstream virglrenderer has the same key and the same zero, so this is old; with the 0056 span and then 0177 the wasted link was no longer the stall but the draw's own link was still on its path, and it is the same population as the pf209 slow submits' `links=` and `shaders=` (62 of the 70 >= 400 ms).  Change (0179): the key no longer holds the primitive (`prim_is_points` is a local that feeds `coord_replace`); `vrend_log_variant_diff` logs, for the first 24 and then one in 16 of the second-and-later variants of a selector, the fields that differ (`gpud vrend: gl-jobs variant #n stage= draw= prim= differs: ...`), so the next console log says what else the link-time state lacks (framebuffer origin and formats, rasterizer, alpha test, sampler views).  A vertex shader is still translated twice per program (the draw selects it before the fragment shader and again after, upstream issue #180); only a translation, no GL compile.  Host test: `programs: 4 made by the guest's link, 0 by a draw, 4 used by a draw` in all `run.py` variants (the assertion is in `run.py`; separable programs are pipelines a draw makes from linked stages); mutant `mutants/prim-key.patch` (the primitive back in the key): `3 by a draw`, killed.
[INFERENCE] The statement above that the pf209 slow submits' links and shaders were these mismatched variants is not shown by that log: it did not say who made a program, the hook or the draw.  What the host test shows is the mismatch itself and its fix; the next console log's `programs hook= draw= hook_used=` (draw near 0 if the console's link-time state matches) and `gl-jobs variant` lines decide.
Zink's own background compilation and pipeline libraries are already on in gpud: the console log says `gpud native Zink disk cache screen_ready=1 optimal_keys=1 gpl=1 shader_object=1` (`logs-9530.log`, 4,961,808 ms; `zink_screen.c` turns `have_EXT_graphics_pipeline_library` off when `optimal_keys` is false), so `glLinkProgram` on a worker context starts Zink's `gfx_program_precompile_job` (its `cache_get_thread` pool) and a draw of a program that was linked ahead finds the libraries compiled or being compiled; nothing is left to enable there.  What 0177 and 0179 change is that vrend now asks for that link ahead of the draw, off the submit path, and that the draw asks for the same program.

**The 4.9 s `vrend_gl_jobs_wait` of pf277 (the first console session with 0177), and what it was (vrend 0177, second version).**  Evidence: stack samples of the log (`logs-9530.log` at 173-174 s of the session, symbolized with the pf277 `ps5wl-compositor.elf`, which is not stripped): ctx 5's draw thread in `vrend_gl_jobs_wait <- vrend_program_finish <- vrend_select_program <- vrend_draw_vbo` for 3.3 s, ctx 11's draw thread, with the renderer lock held (`virgl_lock held_ms=3612`), in `pthread_mutex_lock` called from `add_shader_program` on a mutex owned by another thread (`stall-wait kind=umutex owner_name=pool`), and the two draws (`slow-submit links=1/4909 ms`, `draws=1/3944 ms`) ending in the same millisecond (174,824 and 174,827 ms).  The only mutex `add_shader_program` takes is `vrend_binary_lock` (`vrend_binary_init`), and the thread that held it was the worker that ended the first LINK job: the job saved the program's binary after the link and, before the first save of a process, counted the cache directory under that lock, which on the first run after the layout change also unlinks the thousand `%03x.bin` slot files of the old layout (a stat and an unlink per file on the console's storage).  The job was done only after that, so the draw that waited for it waited for the walk, and every other context's `add_shader_program` waited for the lock behind the first draw, with the renderer lock.  [INFERENCE] the walk's duration (nothing of it was logged; the old directory's file count and the console's unlink cost are not in the log); what the evidence fixes is who held what and that all three ended together.  It is a one-time cost of the new layout per console, but a walk under that lock is wrong in any case: a cache of 768 MiB is tens of thousands of stats.

Change: the directory is counted, and evicted from, on a detached thread (`vrend_binary_maintain`, started when the directory is first found and when a save brings it over its cap), with no lock the submit path takes; `vrend_binary_init` takes its lock only until the first call has answered; the byte count is atomic; the job saves its program and ends, whatever the walk is doing; the walk logs `gpud vrend: gl-jobs binary directory ms= files= MiB= evicted= legacy_removed=`.  The three workers are also started when the renderer starts (`vrend_async_prestart`), not by the first job on the draw that queued it (a Zink context's creation, with the renderer lock held).  Host test: `run.py --scan-ms 100` (the preload makes every lstat and unlink under `vrend-programs` take 100 ms, 40 files of the old layout and 40 of the new in the directory, a 4 s walk): every client's first frame within 1.5 s (34-210 ms with the change); mutant `mutants/binary-walk-inline.patch` (the walk on the thread that asks for it): A, B and C wait 2.1 s, 4.2 s and 3.9 s, killed.  `mesa_glthread` must be false for any rig of gpud-host (the compositor sets it; with glthread on, the owner's glAttachShader is still queued when the worker links: "no shaders attached", seen in `tests/vrend-wait/run.py`, which did not set it).  Not explained by this: the draws of 3-7 s of the same session with `links=0 shaders=0` (`slow_draws`, `max_draw_ms` up to 7,076): time inside Zink's first draw of a program and the like, and `wall_ms` of 3-4 s with `draws=` of 16-19 ms: the next log (`gl-jobs` lines now reach the collector) and the stack samples decide.

## "Processing Vulkan shaders": the Fossilize replay's compile rings slept on the SDK allocator again, the large classes' cap was the reason (pf95b, 2026-12-20; `ps5wl_slab` cross-shard steal, large share half of 768 MiB)

What the collector log says about the replay (`logs-9530.log`, the guest booted at ~4,965 s of the host clock; the replay ran 5,213 s to 5,237 s, 12 `fossilize_repla` Venus contexts, so 12 compile rings):
- Rate: 24 s of replay, ~96 `vkCreateGraphicsPipelines` a second in all (each compile ring: `sampled_ops 65=120/14,750,175 us` per 15 s window = 8 creates a second, 123 ms each, op 65 busy 98% of the window).
- CPU: the 12 rings used 46 s of CPU in 200 s of ring wall (23%, user 88%, sys 12%), that is 2.7 of the 13 CPUs; the guest's load average was 2-4 and `lease: load running=13-14` (the lease's own count), so the console was not saturated.  Per create: 123 ms wall, 28 ms CPU.  The 152 `slow pipeline` lines of the replay: wall 52.6 s, CPU 6.4 s, `wait_ms=0` (not the in-flight dedupe wait), `compile_ms` = wall: the time is inside the compile, off the CPU (typical: `wall_ms=330 cpu_ms=45 stage_ms=FS:120,VS:150`).  Stage helpers (0130): `par=140/125/1749/802/1`: 802 of the jobs declined by the 4-thread cap, 1 helper; that code is not the gap with 12 rings compiling.
- Where the 77% went: the allocator.  `heap-sdk:` (calls / TSC ticks>>10 / slow / slow ticks>>10 / max / C++ declined; TSC 1.596 GHz) between 5,218 s and 5,341 s (everything of it is in the 17 s of the replay): `le8k` 700 -> 150,386 calls and 5.4 M -> 53.9 M ticks_k, `le32k` 8 k -> 137 k calls and 118 k -> 77.4 M, `le64k` 375 -> 21.7 k calls, `free` 61 k -> 445 k calls and 119 k -> 131 M: **~173 s of thread time inside the SDK allocator (its mutex wait included) against ~200 s of the rings' wall**, 270-360 us per call (the cheap `le2k` calls: 20 us).  The six busiest threads (`heap-sdk-thread`) spent 12.4 s each of the replay's 17-24 s there.  `heap-slab:` says why those calls were not the slab's: `fb_cap=8442` at 5,218 s and `311,817` at 5,341 s (13.07 M slab allocations in between, the 2.5-56 KiB classes being 1.9% of a compile's size histogram: 303 k refusals is every one of them), `spans_live=10,436` -> `12,349` and `spans_peak=12,349` (193 MiB: 96 MiB of 256 KiB spans for the large classes, which is the quarter of the 384 MiB cap, and 97 MiB of 16 KiB spans).  The large classes were already at their cap before the replay began (the compositor's earlier work left survivors in them), so from the first compile block on, every block of 2.5-56 KiB of 12 threads went to the SDK allocator's one mutex.  The 2026-12-18 note above had counted the demand: 168 MB of live blocks in those classes at 12 threads; the cap gave them 96 MiB.
- The SDK allocator is not slow in itself: it serves ~7,000 calls a second under 12 threads at ~270 us each, the lock hand-over (a sleeping waiter woken through the kernel) being the cost; that is the console's "10-13 thousand voluntary context switches a second per ring" again (this replay: 17,000 per 15 s per ring, 2,600 involuntary).
- Not the cause, checked: the shader cache (`fe: shader-cache bytes=875,184,558 files=884 max=2G`; the replay's pipelines are new hashes: 152 of 152 `slow pipeline` hashes distinct and none seen in the three earlier waves of the boot, so nothing is compiled twice and nothing is a repeat that a cache should have served), the Venus main ring (`cap=131072` rings: in-batch 0.1 s of 95 s), the PC sampler (every op-65 sample of this log is `getcontext`, the signal handler's own frame: `venus_pc_is_getcontext`, no information), page faults (`minflt` 4,400 per ring per 15 s), the disk (`blk hostwait` is the guest's block reads).

The change:
- `ps5wl_slab_alloc`: when no span of the class can be made (the cap, the SDK refused one), it takes a block from another shard's span of the class (`span_steal`, one shard lock at a time; the owning shard serves it and takes its free) before returning NULL.  A (class, shard) that holds no span no longer goes to the SDK mutex block by block while other shards' spans of the class have room.
- The large classes may hold half of the cap (was a quarter); the default cap is 768 MiB (was 384): the registry has 2^17 slots (1 MiB of BSS, 65,536 spans = 1 GiB).  Spans are only held when asked for, and the SDK allocator would hold the same bytes as blocks: the memory the compile needs is what it needs.
- `heap-slab:` gains `steal=` (blocks served by another shard's span) and `large_kib=` (what the large classes hold, against half of `cap_mib`): the next run reads `fb_cap - steal` as the blocks that still went to the SDK.
- The cap is a cap, not a reservation: nothing is taken before a block asks for a span (a span is a `memalign` of the SDK allocator at the moment of the request).  That memory is the console's flexible pool (1 GiB in all, shared with the 4K image spill, whose floor is 256 MiB, and the gpud's exportable images, which keep `VENUS_LINEAR_FLEX_FLOOR` = 64 MiB free), and the pf95b replay did take it: `flex_avail` 738 MiB at 5,206 s, 603 MiB at 5,230 s, 643 MiB after (the SDK allocator's own growth under the 300 k fallback blocks; the slab then held 152 -> 177 MiB).  So the cap alone is not the bound: `ps5wl_slab_set_headroom` (called by `alloc_site.c` with `sceKernelAvailableFlexibleMemorySize` and a floor of 384 MiB = the spill's 256 MiB + 128 MiB of margin) makes a new span (not one from the pool of empty ones, which is held already) conditional on the pool staying at or above the floor after it.  A refused span falls to the cross-shard steal and then to the SDK allocator, which was the only path before this change; `heap-slab:` `fb_flex=` counts the refusals; a failed query is not a refusal.  The slab can therefore never be what takes the pool below 384 MiB, let alone 64 MiB; the SDK allocator itself, the spill and the images are bounded as before.  Host test `headroom` (a hook of floor + 6 spans minus the spans held: 5 spans made, the 6th and a 256 KiB one refused, pooled spans reused, 1 MiB under the floor refused, served again with room; the mutants without the hook and without the floor are killed).

Host test (`common/bigheap/test/slab.c`, kvmhost, gcc -O2 -Werror, ASan/UBSan clean on the new scenarios): `large-cap` (half), `steal-large` and `steal-small` (one thread fills the cap and frees every other block; 64 live threads each take one block, all served, `steal > 0`), `wave`: one thread leaves every eighth block of ~100 MiB of large blocks (the survivors pin their spans), then 12 threads hold ~14 MiB each of 2.5-56 KiB blocks and churn them 120,000 times.  Result: the SDK allocator is called **1,008 times** (the spans) with the change; with the old behaviour (a quarter of 384 MiB, no steal) **1,062,256 times** (531,128 refusals); with only the quarter (steal on) 715,902 (steal 177,544); with only the steal 1,036 (the 768 MiB cap covering the demand).  Mutants killed: no steal (`steal-large`, `steal-small`), quarter cap at 384 MiB (`wave`, `large-cap`).  Console untested: the check on the next run is `heap-slab:` `fb_cap - steal` near 0, `heap-sdk:` ticks_k growing by a few M instead of ~270 M in a replay, the compile rings' `cpu_us` / `wall_us` (23% before) and the replay's duration (24 s for 12 rings and ~2,300 pipelines; ~96 creates a second before).

## KWin's composite fence retired 20 ms late beside a game: the owner's query poll came back on a fixed 20 ms timer (2026-12-20; `vtest/gpud_query_retry.h`, `tests/query-retry.c`, `tests/vtest-query-retire-latency.py`)

**The report.**  Half-Life 2 beside the desktop (4K output: `gpu sc last flush=3840x2160`): "acts like its fps is capped at vsync/2"; with the engine capped at 30 the cadence is smooth; vsync on jumps between 30 and 40; vsync off runs 70-80 fps and the further from 30, the worse the cadence.

**What the log shows** (collector pf95b, the HL2 session from compositor uptime 5237 s; the 15 s `gpipe` lines and the 125 ms pf windows, 4 s apart, decoded with `ps5/pf/pf_analyze.py`'s `read_run` and merged on the core clock).
- The compositor and the core are not where a vblank goes.  One cycle in a pf window: `DRM_ATOMIC` (KWin's commit) -> `DRM_RESOURCE_FLUSH` queued 0.06 ms -> `COMP_ZC_RECV` 0.1 ms -> `COMP_FRAME_EVENT` 0.02 ms -> render 0.5 ms -> `COMP_FLIP_SUBMIT` -> `COMP_ZC_DONE` -> the guest's flip fence signalled 0.1 ms later: 1.0 ms from the commit to KWin's page-flip event whenever the frame's writer fence was already retired (`gate_free`).  The `gpipe` `flip=` (present -> done) is 0.7-0.9 ms when the compositor is idle.
- Every KWin frame beside HL2 is held by the writer gate: `gpipe gate_writ` 415 of 714 flushes in the 5395 s window, 15.7 ms on average.  And `gap + gate` (the time from the previous `done` to the retirement of the composite's fence) is **26.5 ms (24-27) in every gated frame of the vsync-on windows, whatever `gap` was (1.2-15.9 ms)**; in the vsync-off windows (HL2 100-220 submits a second) it is 26.5, **46.7**, 70 ms.  The retirement times of the 5395 s window are exactly 25.0 ms apart.  That is not GPU time: the composite's `RADV_GPU` span is 0.2-0.5 ms and ends 0.2-0.3 ms after its `RADV_SUBMIT`.
- The pf records of the same windows say what retired the fence.  For each composite, vrend's sync wake makes the accept thread write KWin's query pipe (`GPUD_VIRGL_QUERY_PIPE` b=0, ctx 5), the owner drains it (b=1) and nothing retires (no `GPUD_VIRGL_RETIRED`); **20.1 ms later the owner drains again with no wake in front of it and `GPUD_VIRGL_RETIRED` follows within 0.05 ms**.  In the ten 5370-5410 s windows (about 45 composites) 42 first polls of KWin retired nothing and 38 of those 42 lie inside another connection's long lock span (`GPUD_LOCK` class 2/4, 0.5 ms or more: HL2's SUBMIT_CMD2, ~4 ms of every frame); each was followed by the timer poll that retired the fence.  In the windows of 5500-5600 s (vsync off) 55 KWin fences retired after one timer poll (20 ms), 10 after two (40 ms), 1 after three.  HL2's own fences (ctx 0x5e) retire 0.2-0.3 ms after their wake: their polls find the lock free.
- The mechanism is in `vtest.c`: a fence whose stream held a GL query is a query-gated fence (KWin's render-time query on every composite, HL2's occlusion queries); it retires only on its context's owner thread (`virgl_poll_client_queries`), which takes the renderer lock with a **try-lock** (`gpud_fair_trylock` fails when the lock is held or anyone is queued) and, when that poll retires nothing, asked again after a fixed **20 ms** (`virgl_query_due = !serviced || retry ? now_ms() + 20 : 0`), and the accept thread does not wake it again meanwhile (vrend patch 0100: `query_wake_pending` stays set until the owner's poll runs).  The GPU had finished the composite 0.2-0.5 ms after its submit; the fence reached the core 20 ms later.

**Why the three settings look as they do.**  KWin starts its next composite when the previous flip event arrives, so a frame costs the composite's CPU time (about 7 ms of KWin in the guest in the pf window above: `DRM_EXEC` of the composite to the `DRM_ATOMIC` that follows) plus the retirement wait.  [INFERENCE: with the engine capped at 30 fps the game holds the lock for 4-5 ms of every 33 ms, so a failed first poll costs 20 ms that the 33 ms budget absorbs; the user's "smooth" fits.]  At 60 Hz the budget is 16.7 ms: one failed first poll (the lock is held for ~4 ms of every game frame, more when the game submits ahead) makes the frame two vblanks long, ~27 ms = 37 fps with a game at 50 submits a second, and with vsync off the game takes the lock more often, the second poll fails too (46.7 ms) and the cadence follows the number of failures: the further the game runs from 30 fps, the worse.  [INFERENCE: the 30-40 fps the user sees is those 25-27 ms cycles on the vblank grid; the log's `profile frame` of the 5397 s window has 688 flips in 15 s, 212 of them over 20 ms, mean 21.8 ms.]

**Changed.**  `vtest/gpud_query_retry.h`: after a poll that retired nothing the owner polls again in **1 ms** when it could not take the renderer lock (the holder is inside one submit), and after 1, 1, 2, 2, 4, 4, 8, 8, 16, 16 ms and then 20 ms when vrend ran the poll and a query had no result (a slow result costs a few polls, a stuck one a poll every 20 ms as before).  `virgl_poll_client_queries` itself is unchanged: still a try-lock, so its lock order against the owner lock and the registry is untouched.  New default-off phase-hist line (`PS5WL_GPUD_PHASE_HIST`): `gpud phase-hist interval_ms= query-poll retired= lock_busy= blocked= | retry_wait_us n= p50= p95= max=` (polls by outcome; the wait from the first poll that retired nothing to the poll that did).
Not changed: the accept thread's 20 ms fallback for ctx0 fences (`fallback_ms`, Venus); the owner's poll still never waits for the lock (a blocking acquire would queue it behind every submit and needs an audit of the owner lock against `virgl_flush_all_deferred_locked`).

**Host tests (kvmhost, gpud-host `-Dvirgl_gl=true` with the patched vrend on Zink over lavapipe, `-DPS5WL_GPUD_TEST_SLOW_GL_FENCE=1`).**  `tests/query-retry.c` (the policy: 1 ms for a busy lock whatever the count, 1/1/2/2/4/4/8/8/16/16/20 for a missing result, never 0, never above 20; a 5 ms submit costs 5 polls and 5 ms, not 20).  `tests/vtest-query-retire-latency.py`: a stream with an occlusion query on vrend's gated context, the gate opened 0-12 ms later, 60 rounds, the time from opening to the fence's retirement.  Old binary: median 0.4-9.9 ms, **p90 15.6-18.0 ms, max 19.8-22.1 ms** in three runs (about two rounds in five wait for the 20 ms poll); new binary: median 0.11-0.12 ms, **p90 0.17-0.26 ms, max 4.0-5.5 ms** in three runs (6.2 ms in 300 rounds, one 12.8 ms round once on a loaded host).  Passes with p90 under 8 ms and max under 15 ms; `--expect fail` against the old binary is the mutant check.

**What the next console log must show.**  `gpipe gate_writ` average under ~3 ms instead of 16-21 ms; `gap + gate` no longer clustered at 26.5 / 46.7 ms; `gpipe frame_iv` 16.7 ms and `gpipe win frames` ~900 per 15 s with HL2 vsync on; the KWin context's `fence_avg` in `gpipe ctx` near the composite's GPU time (a few ms) instead of 13-17 ms; `gpud phase-hist ... fence submit_to_retire_us` p95 under 20 ms (32 768 before); and the new `query-poll` line with `lock_busy` of a few hundred a window and `retry_wait_us` p95 of 1-2 ms.  With vsync off the game's own cadence is then limited by its submits and the renderer lock (`virgl-lock busy_permille` 300-370 in those windows), not by the 20 ms poll.

## A game's occlusion queries each submitted the host driver's batch in the middle of the stream (2026-12-20; vrend patch 0180, `tests/vrend-query/`)

**The log.**  The heavy Half-Life 2 load windows of the pf220 session (compositor uptime 5549 s, 15 s, 567,000 draws): `gpud submit-trace type` `virgl GET_QUERY_RESULT n=7743 avg 57 us` (444 ms), `native zink_flush n=12577 avg 43 us` (543 ms) against `vrend_create_fence n=2417`, `native vkQueueSubmit n=9248`.  Every submit ends in one fence (one flush); the other ~10,000 flushes a window are queries.  Of the 8.1 s gpud spent in submits in that window, the draws were 5.35 s (glDraw 2.29 s, vrend's state work 3.06 s), the other commands 2.73 s, of which the queries and their flushes ~1 s.

**Why.**  Mesa's virgl encodes GET_QUERY_RESULT right after END_QUERY (`virgl_end_query`), inside the stream.  vrend's `vrend_get_query_result` asked the driver at once (`glGetQueryObjectuiv(GL_QUERY_RESULT_AVAILABLE)`), and Zink's `zink_get_query_result` answers a query whose batch is still unsubmitted by submitting it (`if (zink_batch_usage_is_unflushed(query->batch_uses)) { pctx->flush(...); if (!wait) return false; }`): a `vkQueueSubmit`, a new command buffer (every state of the draws that follow is emitted again) and an answer that is "not ready" in every case (the GPU has not run it).  The query then went on the waiting list and was read after the fence.

**Changed (0180).**  `vrend_sub_context.flush_seq` counts the `glFlush` that `vrend_renderer_create_fence` makes; a query remembers it at END_QUERY (`ended`, `end_flush_seq`) and `vrend_get_query_result` does not ask the driver while the two are equal: the query goes on the waiting list as before, the fence made after the stream is gated on it as before (`query_through`), and the fence poller reads it once that flush has happened.  A query of an earlier submit is asked at once, as before.  A flush vrend does not count (a read-back's `glFinish`) only makes an answer wait for the fence, never wrong.

**Host tests (kvmhost, gpud-host `-Dvirgl_gl=true` with the patched vrend on Zink over lavapipe, `GALLIUM_THREAD=0` as on the console).**  `tests/vrend-query/run.py`: a GLES2 client (`client.c`) draws 233 draws per flush with the state changes of a Source-engine frame, an occlusion query around every 20th draw (asked for after the next flush, as a game does) and a read-back every third flush, and ends with eight queries in one batch around a draw that covers the target (1) or has an empty scissor (0), polled until available; `tests/zink-readback/layer.c` (a Vulkan layer) logs every `vkQueueSubmit` of gpud-host.  Without 0180: **1.11 submissions per query** (10,008 for 9,006 queries and 773 flushes; 8,392 for 7,550 queries in the test's run), the test fails (`--expect fail` holds); with it: **0.11 per query** (707 for 6,152 queries: one per flush and one per read-back, exactly), every proof query right and available, no GL error.  On lavapipe a query-heavy client is not faster (the software GPU used to overlap with the decode through the mid-stream submissions and now starts at the end of the stream: 19-24k against 18-30k draws/s, within the run-to-run noise of this rig); gpud-host's non-draw time per submit fell 1380 -> 287 ms in the 15 s phase-hist window of the same client (`gl-submit other_ms`).  The console's GPU is idle in these loads (a batch's wait is ~0.1 ms, `zink_read_map` 104-113 us), so the mid-stream submissions only cost; that is not measured until a console log has the lines below.

**What the next console log must show (HL2 load windows).**  `native zink_flush n` and `native vkQueueSubmit n` near `vrend_create_fence n` + the read-backs' flushes (about 2,400-5,000 instead of 12,577 / 9,248), `virgl GET_QUERY_RESULT avg` single digits of us instead of 57, `gl-submit other_ms` lower by ~0.5-1 s of 15, and the query-gated fences' `fence_avg` unchanged or better.  If `fence_avg` of the HL2 context gets worse the queries' results now wait for the fence's own flush: raise it with the owner of the query poll (`vtest/gpud_query_retry.h`).

## Steam's "Processing Vulkan shaders" froze the console in the pf222 session: what the collector log shows, and what was changed (2026-12-20; `ps5wl_slab` aligned allocations, 3/4 large share, `heap-sdk-inflight:`)

Session (collector pf95b `logs-9530.log`, host clock 148 s to 571 s, the console's last gasp at 571.6 s): Half-Life 2's Fossilize database.  Steam ran `fossilize_replay` as short-lived processes, 12 at a time and replaced as they finished: 29 live Venus contexts at the peak, ~100 created and destroyed in 150 s, `heap-slab` allocs 98 M (the 2026-12-20 pf95b replay of another game: 17 M in 17 s).  The build had the slab's first change (768 MiB cap, half for the large classes, cross-shard steal, flexible-headroom bound: `fb_flex=0`, `flex_avail` never under 564 MiB).
- Not memory: `flex_avail` 564-618 MiB (floor 384 MiB never reached), direct pool largest free run 2.0-3.9 GB, balloon policy fine, guest `MemAvailable` 2.9-3.4 GB (`MemFree` ~20 MB is page cache), no FATAL, no signal, no abort, the GPU idle (`infl=0`, `cp_stat=0`, submissions 47,755 -> 47,869 in the last 200 s: the desktop produced no frames).
- The renderer lock: `virgl-lock` `hold_us` max 4.6 s, 7.0 s, 5.5 s in the 346-378 s windows (acquisitions 22,578 -> 311 a window, busy 812 / 500 / 693 permille); `vtest slow-request` 69 lines, KWin's context 2 (`RESOURCE_CREATE_GLOBAL`, `ATTACH_RUNS`, `TRANSFER_PUT`) waiting 1.4-16 s in `vrend-context-unbind`, repeating 20.0 s waits at 527, 547 and 567 s.  `stall-sample virgl_lock` names the holder: a GL worker (ctx 22, Zink on libgallium) asleep in `ps5wl_posix_memalign` -> libSceLibcInternal -> `pthread_mutex_lock`'s wait path while holding the lock for 3-4 s at a time.
- The SDK allocator: `heap-slab` `large_kib=393216` (the whole half-share), `fb_cap=1,104,678`, `steal=477,699`: 630,000 blocks went to the SDK allocator (`heap-sdk` le8k 220 k calls, le32k 357 k, le64k 51 k) and single SDK calls waited 2.6 s (334 s), 7 s (367 s), 17 s (442 s) (the same maximum in every bucket: one hold, everyone behind it).  The last PC-sampler window (571.0 s) has all 12 compile rings (`vkCreateComputePipelines`) at libkernel `+0xc761` / `+0x3ef1a`, the mutex wait path.  From 404 s KWin's `ATTACH_RUNS` worker sleeps on umutex 0x8833f3a20 owned by tid 102338 (named `thread`; the stall sampler gets "no registers": the owner is inside a console call that holds the sampler signal off, or in a kernel sleep) for 160 s; between 499 s and 527 s the whole process made 30 SDK calls and each waited ~2 s.  The console died at 571.6 s with ordinary heartbeats in the last gasp: no panic text, nothing written: a hang watchdog or the video-out stall.

What was changed (not a proof of the owner): the slab serves aligned allocations up to 4 KiB (the lock holder was in `ps5wl_posix_memalign`; 64-byte aligned requests never reached the slab), the large classes may hold three quarters of a 1 GiB cap (registry 2^18 slots; the flexible-headroom bound of 384 MiB stays the real limit), and the router records who is inside an SDK call: `heap-sdk-inflight: pthread= owner= role= bucket= age_ms= site=` every 15 s for threads in the SDK allocator for 500 ms or more, longest first.  The next freeze names the holder (its pthread key joins the census thread rows: owner context and role) or, if the list is empty while threads wait, shows the holder is outside the router (libc's own allocations: stdio, thread creation, emulated TLS), which `strdup` / `asprintf` / `getline` / `fopen` in the Mesa DSOs would be (none of them is wrapped; `build.py` wraps malloc, calloc, realloc, free, posix_memalign, aligned_alloc, memalign, malloc_usable_size, mmap, munmap and the C++ operators).
Host test: `aligned` (alignments 32-4096 over 11 sizes, stamps, interior frees, reuse without overlap, router without an SDK call, realloc of an aligned block), `inflight` (a thread held in `__real_malloc` is listed oldest first with its bucket and site and gone after it returns; mutants without the enter or the leave fail), `large-cap` (3/4); full suite, ASan/UBSan and the C++ wrapper test pass on kvmhost.

**The pageable-heap lead (docs/PS5_SWAP_RE.md, PS5_MEMORY_MAP.md; not yet shown by this log).**  Our 1 GiB of flexible memory, which the SDK allocator's heap and the slab's spans live in, is pageable and swap-backed (`swapdev` on NSID1, 64 KiB bios, 12 per round, log-structured), and the `vmwait` deaths of 2026-12-18 (every host block worker asleep in `vmwait`) are the same pager running out of pages.  A thread that touches a swapped-out page of the heap sleeps in the kernel for the swap-in, uninterruptibly (the sampler's "no registers", the 20 s waits), and if it holds the SDK mutex at the time every other allocating thread queues behind it.  What this log has for it: the host's guest-disk workers were saturated on the SSD for the whole freeze (`blk hostwait total` busy 428 of 430 ticks at 474-546 s, wmesg `nsid1_wa` / `a53iowcm` / `BfsGrabF` / `BfsClSs2`), so a swap-in would queue behind that; what it lacks: the console's `vm.stats.vm.*` counters read -1 (`beacon-vm` all -1 in every session), so nothing said how many pages were free, wired or swapped.  New: `fe: beacon-vm2` every second reads `vm.swap_total`, `vm.swap_reserved`, `v_swappgsin/out`, `v_swapin/out`, `v_vnodepgsin/out`, `v_intrans`, `v_vm_faults`, `v_pdpages`, `v_laundry_count` (-1 for any the kernel lacks) and, every 15 s, `vm.vmtotal` (threads in page wait `pw` and disk wait `dw`, free pages, resident and virtual pages).  Next freeze: `swappgsin` rising or `pw` high while `heap-sdk-inflight:` lists a thread = the heap is being paged; the fix would then be to keep the slab's spans out of pageable memory (direct memory through the large-block heap's backend, bounded by its headroom: the direct pool had 2.0 GB free) or to wire them; not done blind, because wiring 600 MiB of a ~2 GiB pageable pool can itself cause the vmwait death.

**What a Venus context costs the host, from the pf222 counters (what is visible, and what is not).**  Per-context heap (`heap-owner: ctx=1000xx`, the contexts' own malloc): 18 contexts seen, median peak 6.3 MB, mean 10.6 MB, largest 37 MB (a context that keeps its pipeline cache), an idle device 1.4 MB; 20 live contexts are ~200 MB of heap.  Thread stacks: `gpud thread stacks` 24 -> 66 slots in use of 1 MiB direct-memory slots (125-228 slots, 115 threads pooled idle; a slot is used 310 KiB at most), so ~3 MiB per context in committed stack, from direct memory, not from the page pool.  Page tables of the projections: `stats: ptres` in use 1,756 -> 9,204 pages of 16 KiB (+116 MB) between 367 s and 405 s while live contexts went 11 -> 20, but that is a pool reserved at boot (24,290 pages, 380 MB), so it does not draw on free pages during the replay.  The `own-rss` of the compositor went 1,769 -> 2,421 MB over the same 40 s and then stayed (2,421 MB to 525 s): heap +117 MB, stacks +42 MB, page-table use +116 MB, the rest the desktop's and the replay's device memory.  A RADV device's own BOs are not separable in this log: `host-memory: radv devices=` lists two or three devices (the desktop's, the game's), not the Venus devices, and `radv/ps5: device= owner=venus` is logged for five of them; the `heap snapshot capacity_mib` fall (3,713 -> 1,972 MiB between 159 s and 357 s) follows the desktop device's and the game's BOs (dev1 751 -> 917 MB, dev2 2,868 MB), not a per-fossilize-device step.  So the replay's own host cost, from what is logged, is ~15-20 MB per live context (~300-400 MB at the peak), small against the 5.95 GB the guest holds wired (`trail b: wired_mb=5952`) and the ~2.4 GB of compositor memory; none of it explains by itself why the free pages ran out at 330 s.  The kernel-side cost of each Fossilize worker as a host process (vmspace, kernel stack, page tables, the core's per-process objects) is not in any counter; the baseline of free pages before the replay is not either (the `vm.stats.vm.*` reads are -1): both come from `fe: beacon-vm2` (`free`, `rm`, `arm`, `pw`, swap counters) and its difference between the first Fossilize process starting (`gpu ctx create name=fossilize_repla`) and the first `vmwait` sample.  Not capped: the number of Fossilize processes is the guest's (native Linux runs them unthrottled).

## The owner's query poll reserves the result buffers of its pending queries, not every resource its connection shares (2026-12-20; vrend patch 0181, `virgl_claim_query_resources`, `tests/vtest-query-poll-shared.py`)

**Why.**  After the 20 ms retry was cut to 1 ms (the section "KWin's composite fence retired 20 ms late beside a game" above) the poll still could not run while another connection was inside a submit on a resource the two share: `virgl_poll_client_queries` did `virgl_shared_blocker(c)` + `virgl_claim_shared(c)` over **every** shared reference of the connection before it let go of the renderer lock for the native query read.  KWin's shared set holds the frame buffers it imports from its clients; HL2's submit keeps its frame buffer claimed for the whole of its decode, so KWin's poll (`peer_submit` in the phase-hist line) waited out the submit, and, the other way round, HL2's next submit waited for any poll of KWin that held the buffer.  The poll uses none of those buffers: it reads the context's own query objects (`glGetQueryObject`) and copies the result into the guest buffer of each query.

**Changed.**  vrend patch 0181: a query remembers the guest id of its result buffer (`res_handle`), and `virgl_renderer_context_query_resources(ctx, ids, max)` returns the distinct ids of the queries on the context's waiting list (the list `vrend_check_context_queries` walks; the owner's thread only).  `vtest.c`: `virgl_claim_query_resources` reserves exactly those buffers **that other connections share** (`ref->shared_link`; the `submit_owner` / `access_waiters` protocol of the submit claim, per resource), `virgl_release_query_resources` lets them go; a connection with more than 8 result buffers reserves everything as before.  A result buffer only this connection uses needs no claim: `virgl_submitting` is set around the span and `virgl_attach_ref` refuses to share a private buffer whose owner is submitting.  If another connection is inside a submit on a result buffer they share, the poll still waits (`peer_submit`, retried every millisecond).  The lent GL span touches nothing else of the connection: `vrend_finish_context_switch` only makes the context's GL context current.

**Host test (kvmhost, the rig of that section).**  `tests/vtest-query-poll-shared.py`: connection W (`slow-native-framebuffer-clear`, its clear sleeps 2 s in a native span with the framebuffer F reserved) and Q (`query-prefix-blocked`, query-gated fence) share F; Q's fence is submitted first and waits for the query gate, W's clear starts, the gate opens 1.2 s in.  Private result buffer: old binary the fence retires 0.8-1.3 s later, when the clear ends (three of three runs); new binary 0 ms, the clear still running.  Result buffer shared with W (W's span has it reserved): old and new both wait for the clear (0.8-1.3 s), so the exclusion is kept.  The hook makes the owner's poll wait natively on the gate with its reservations held, so the test also shows the other direction: with the old claim W's clear started late (2.3 s instead of 2.0 s) behind Q's poll.  Not run: `vtest-virgl-lock-concurrency.py` and the other synthetic-marker tests, which already fail at HEAD in the rig: their `synthetic guest ... begin` markers are never in the gpud log [INFERENCE: `gpud_virgl_log` prints ERROR and above to stderr and only collects WARNING lines per thread, so `virgl_warn` markers are dropped; not confirmed].

**For the lock work.**  The claim set is now explicit and small at the query poll (sites 3/4 of the global-lock report); if the claims move under per-resource locks, `virgl_claim_query_resources` / `virgl_release_query_resources` are the two functions to adapt.

## pf222 Fossilize freeze: the host file cache lead and the compositor's RSS growth, from the log (2026-12-20; `guest-procmem iow`)

**Host cache writes of Mesa are not it.**  `fe: shader-cache` (the native Mesa cache directory, which the RADV and Zink databases and the vrend binary cache write) grew from 876,112,830 to 877,014,632 bytes between 343 s and 463 s (+0.9 MB, files 143 -> 203); no `disk shader cache: dropped write` line (patches 0114 / 0132 bound the queue at 16 MiB a cache and 64 MiB a process, and nothing reached it).  The database files are written with stdio (`fwrite` + `fflush` at each 64 KiB block edge) and read with `pread`, buffered on BFS, but the replay wrote almost nothing there.
**The guest's disk is buffered on the host, and it wrote 7 GB.**  `docs/PS5_BLK_PATH_ANALYSIS.md`: the core's host calls are plain `kern_preadv` / `kern_pwritev` on BFS part files, "no O_DIRECT/O_SYNC seen" (the core has no `fadvise` import either), so every guest block goes through the host's buffer cache.  `pf core vit blk=` deltas, 10 s steps: reads 21-75 MiB/s from 357 to 397 s (the Fossilize databases: 1.9 GB), then writes of **30-50 MiB/s for 190 s** (397-580 s, 650-1,180 ops of ~60 KiB each 10 s, ~7 GB, the session total 10.3 GB), while the guest's own counters say the same (`nr_dirtied` 183 k -> 1.88 M pages from 415 s to 579 s, ~42 MB/s; `pswpout` 21 -> 127 pages: it is file writes, not swap; jbd2 of vda: 479 transactions, 2.8 s average commit, running transaction 580 ms; `pressure/io some avg10=14`).  The host's block workers were asleep in `vmwait` at 330-354 s (55-89% of `blk hostwait` samples), then in `nsid1_wa` / `a53iowcm` / `BfsGrabF` / `BfsClSs2` / `getblk` with `busy` 428 of 430 ticks from 474 s: the SSD saturated by that write stream and the host buffer cache short of buffers.  The `vmwait` window (330-354 s) precedes the write stream and follows the read stream of the databases (357-397 s starts the reads; the free pages ran out before), so both directions are candidates.  Which guest process writes it is not in the log: `guest-procmem io` listed readers only.  New: `guest-procmem io total_write=` and `guest-procmem iow pid= comm= write= wchar=` (the six processes with the most `write_bytes`, at least 20 MiB, every 20 s; tests/guest-sampler.sh, mawk and busybox awk).  What would bound it: `O_DIRECT` (BFS wants 64 KiB aligned whole-block writes, which the core already makes) or a drop of the written range from the host cache (`kern_fadvise` is not imported), in the core's `dev_blk_file.c` / `ps5_hostfs.c`: the kernel-resident core is under its own build and acceptance rules (docs/KERNEL_LKL_PLAN.md), so this is handed to its owner, not changed here.
**The compositor's RSS.**  `own-vmmap status` (a 16 KiB-page map walk every 15 s): `default_resident` 425 MB at 343 s -> 610 MB at 418 s, then flat; `direct_virtual` 253 MB -> 1,780 MB (`direct_resident` is 32 KiB: direct mappings are not resident pages); `file_resident` 10-19 MB (every file mapping, the cache index's included); `shm` 0; `other_resident` 13 MB.  `own-rss` (2,421 MB) is the sum, `default_resident` + the direct mappings, which is why it exceeds the pageable footprint: the pageable part is ~0.6 GB (flexible memory used ~460 MB of 1 GiB, `flex_avail` 564 MiB).  The +185 MB of anonymous resident memory: the 256 KiB spans of the slab's large classes (`<=1M` regions 45 -> 232, 25 -> 130 MiB), `=2M` regions 22 -> 46 (44 -> 92 MiB), `>8M` regions 8 -> 13 (203 -> 245 MiB).  The +1.5 GB of direct mappings between 358 s and 418 s is the guest's GPU resources (`gpud guest-res live` 31 -> 768 MiB: the desktop's 4K render targets) and RADV BOs; file mappings and shm windows are 10-19 MB and 0, so neither the cache files nor the in-place windows are where the growth is.

## virgl_lock, step 1: no EGL bind or unbind under the lock on the guest path; the hold-time line; why the wait hook only ever said "unheld" (2026-12-20; vrend patch 0182, `virgl_owner_enter/leave`, `gpud lock-hold:`, `tests/vrend-wait/`)

The ranked plan of `gpud-global-lock-report.md` (4 steps, each its own commit): 1 no lock across a bind/unbind, a blocking driver call or a wait; 2 decode out of the lock; 3 retire the ctx0 lease; 4 replace the broadcast FIFO.  This is step 1.  What it does and does not close is stated against the tests, which are what carries it.

**The wait hook was not broken.**  Every `gpud renderer-wait:` line of the collector log says "the thread does not hold the lock" because `unheld` counted two kinds of thread: a GL request thread inside a span that already let the lock go (a draw, a compile, a read-back; correct) and every other thread (a Venus ring / queue thread, the sync thread: they never held it).  The counter could not say which; the line now does (`unheld=N, of which GL request threads inside a lent span=M`).  [INFERENCE for the console log; no line in it names the thread.]  `[H]` what the code does when a GL thread holds the lock at a wait: `tests/vrend-wait --mode release --on state` pauses vrend's own `glBlendColor` (called in the middle of a stream's decode, not in a lent span) through the hooks: `lock held at the call=1, released by the hook=1`, the other two clients drew 604 / 609 frames inside the 1500 ms pause; the same pause with the lock kept (`--mode control`) leaves them at 0 / 0, and a pause that does not call the hooks (`--mode blind`, which is the SDK-allocator sleep of the 2026-12-20 Steam / BL4 / Spotify stalls) also leaves them at 0 / 0 (FAIL, kept as the target of step 2).  A hook only helps a wait that calls it; nothing calls it around a sleep on the SDK allocator's mutex, so that class goes away only when decode is not under the lock (step 2).

**EGL bind and unbind no longer run under `virgl_lock` for a guest connection's own request.**  Before: `virgl_end` unbound the thread's context under the lock after every section (an `eglMakeCurrent(NULL)`: Mesa's display mutex, and Zink flushes on an unbind), and the next section's first vrend call bound it again under the lock (`vrend_hw_switch_context`): 10.3 M pairs in the log.  Now (`virgl_owner_enter` / `virgl_owner_leave`, vrend 0182's `virgl_renderer_context_gl_handle` / `virgl_renderer_bind_gl_handle`): the thread serving a request holds the connection's `virgl_owner_lock` for the whole request (it already did), binds the connection's context before the first guest lock section **without** the lock, keeps it current through the request's sections (`virgl_end` skips the unbind unless the section was a ctx0 one) and unbinds after the last one, still owning the connection.  The context is current on one thread at a time because every other thread that uses a connection's context (the retire workers, `virgl_flush_all_deferred_locked` for a context creation) takes `virgl_owner_lock` first; the deferred-fence flush used to test `virgl_submitting`, which no longer says "the context is bound", so it now `trylock`s the owner lock and, for a busy owner, drops the lock and tries again in 200 us.  A ctx0 section on the same thread unbinds ctx0 under the lock and binds the connection's context again right after the unlock.  **Still under the lock: every ctx0 section (CONTEXT_INIT, destroy, CREATE_GLOBAL / ATTACH_RUNS / UNREF publication, the retire workers, the accept thread's poll); step 3 retires them.**

`[H]` proof (kvmhost, gpud-host on Zink over lavapipe, vrend 0172-0182, three virgl clients; `tests/vrend-wait/run.py --on bind --mode blind`; the vrend test hook `PS5WL_GPUD_TEST_BIND_STALL`, compiled only into host test builds, blocks the first bind of a GL context after the arm for 1500 ms, as a bind that waits for Mesa's display mutex does): with this change one client stalls (C, 0 frames) and the other two draw 813 / 822 frames in the pause; the mutant that does not bind ahead of the lock (everything else the same) stalls all three at 0 frames (FAIL).  Under ThreadSanitizer (`--tsan`, `setarch -R`, a baseline of four runs without the pause) the same test passes: 19 reports in the run with the pause, 0 outside the baseline, 0 naming the new functions, the hooks or the lock.  `--on alloc --where request` (a Vulkan allocation on a request thread, off the lock): 553 / 557 frames; `--on state --mode release` under TSan: 200 / 202 frames, 22 reports, 0 new.  `tests/vrend-async/run.py` (the other three-client test) still passes.

**The hold-time line.**  `virgl_hold_close` / `virgl_hold_report` (compiled with the phase histogram): a hold segment of 5 ms or more is counted and, after the unlock, logged as `gpud lock-hold: <us> us by <connection> (holds over 5 ms: N, longest <us> us)` for the 1st, 2nd, 4th ... and every one of 250 ms or more; the 15 s `virgl-lock ... hold_us ... max=` line carries the same segments.  This is what the console check reads: after steps 1-4 no hold over a few ms should be left outside the ctx0 sections.

Not done in this step, on purpose: lend points around every allocation or map in the driver (a Mesa patch around `radv_ps5_memory_alloc_bo`'s kernel calls): it could not reach a sleep inside the SDK allocator's own mutex or any `malloc`, and the structural fix for all of them is step 2.

## The owner's query poll queues for the renderer lock for up to 2 ms instead of try-locking it (2026-12-20; `gpud_fair_timedlock`, `virgl_enter_for`, `VIRGL_QUERY_POLL_WAIT_MS`)

**What the pf226 console showed** (HL2 loading, vsync on, collector log 2022-2454 s, 15 s `query-poll` lines): after the 1 ms retry and the narrow claim the polls that retire nothing were almost all `lock_busy` (248-467 of 914-1776 polls in the busy windows, 27%; `peer_submit` 0-7, `blocked` 0), and the first poll that retired nothing took p50 2 ms, p95 4-8 ms, max 5-13 ms to the poll that retired it (`retry_wait_us`).  `virgl_lock` was busy 6-25% of the time (`busy_permille`), holds p99 128-1024 us.  A try-lock fails whenever *anyone* is queued (`gpud_fair_trylock`: free and nobody queued), so under a game's 5,000 lock acquisitions a second the poll lost the lock to the queue even though the holder was gone within a few hundred microseconds.

**Change.**  The poll takes a place in the FIFO like any other waiter and gives it up after `VIRGL_QUERY_POLL_WAIT_MS` (2 ms): `gpud_fair_timedlock` hands out a ticket, waits on the lock's condition variable and, when the time is out, records the ticket in a table of eight given-up places (`gone[]`); `gpud_fair_unlock` skips those tickets, so nobody waits for a ticket that will not be used and the order of the others is unchanged.  A full table makes a timed waiter wait as an untimed one (never lose a place silently).  The deadline is read off `CLOCK_MONOTONIC` after every wake, so a wall-clock step cannot stretch it.  The poll itself is unchanged (`virgl_enter_for(true, false, 2)`; the old `virgl_enter(true, false)` is the same call with 0 ms), including what a timeout does: `serviced=false`, retried after 1 ms.  The thread is the connection's owner, so for those 2 ms its own requests wait behind the poll; they would wait behind the same queue for the lock anyway.  No lock order changes: the thread holds its `virgl_owner_lock` and queues for the registry as the request path does; a registry holder that wants this owner (`virgl_flush_all_deferred_locked`) try-locks it and, finding it busy, lets the registry go and retries, so the poll gets the lock.

**Proof.**  `[H]` `tests/fair-lock.c` (gcc, kvmhost): a timed waiter gives up after its time and the waiters before and after it are served in order (ticket skipped), is served when the holder lets go inside the time, waits untimed with the table of eight full, and 6 threads x 3000 mixed untimed / `timedlock(0)` / `timedlock(1 ms)` entries keep exact exclusion and leave `next == serving`, `ngone == 0`; three mutants (a skip that does not advance, a give-up that is not recorded, the table-full case ignored) are killed (hang, assert, assert).  `[H]` `tests/vtest-query-retire-latency.py --contenders 3 --max-lock-busy 2` (gpud-host, Zink over lavapipe, a -Dphase_hist build, three connections submitting empty fenced streams back to back, 60 gated rounds): the owner's polls that found the lock taken, in the runs that printed the line: old rule 21, 12, 9, 4, 3, 2; queued rule 0 in every run (nine); gate-to-retire p90 old 0.19-2.23 ms, new 0.25-1.71 ms, max old 0.9-7.6 ms, new 1.1-9.0 ms and one outlier of 122 ms on a host at load 22 (14 cores) -- the latency itself is not separated from host noise by this test, the lock-busy count is.  `[H]` `vtest-fence-defer`, `vtest-submit-status`, `vtest-phase-hist`, `vtest-query-poll-shared` pass on the build.  [INFERENCE] the console gain is the retry wait of the 27% of polls: p50 2 ms to the length of the queue ahead (tens to hundreds of microseconds).

**Console check.**  In the 15 s `query-poll` line `lock_busy` should fall to a few percent of `retired`, and `retry_wait_us` p50 to 1 ms or less; a `gpud lock-hold` line or a `virgl-lock ... wait_us` p99 that rises would mean the poll queued behind something long.

## virgl_lock, step 2: a stream is decoded without the lock (2026-12-20; vrend patch 0183, `virgl_submit_cmd_unlocked_compile`, `virgl_decode_unlocked`, `tests/vtest-decode-outside-lock.py`, `tests/vrend-wait --on state --mode blind`)

**What changed.**  `virgl_submit_cmd_unlocked_compile` takes the lock for the preamble (the blocker wait, `virgl_submitting`, the claim of the connection's shared resources: `virgl_claim_shared`) and, when the claim says `widen` (every shared reference is a plain one: no retained binding, blob, non-Venus alias, retiring resource or backing with bindings), hands the lock back for the whole of `virgl_renderer_submit_cmd` (`virgl_lock_lend`), and takes it again for the epilogue (`virgl_lock_relend`: release of the claim, the waiters, the inflight count, then the pending fence).  Inside, vrend's release hook answers "released" without touching the lock and its reacquire does nothing, so every native span runs as after a real release (the GL test hooks that need a span are still reached).  What is shared stays protected as before: another connection reaches a resource of the claim set only through the owner flag it has to wait for; the connection's GL context is current on this thread (step 1); vrend's own shared state is `virgl_context_table` (a mutex now, vrend 0183), the fence lists (`fence_mutex`), the blitter (its lock), the async compile pool (its lock), `_Thread_local` for the current context, the statistics and the Venus epoch, and the two Venus counters that were plain integers under the old lock (atomics now).  A stream whose claim is not `widen` is decoded under the lock as before; `gpud lock-hold:` says how many were decoded outside / under it (`streams decoded outside the lock N, under it M`).  The Venus read lease is closed before the lock is taken again (a lease holder waiting for the lock would gate the producers' submits that another lock holder waits for).  The fence of the submit is still created in a lent span, i.e. through two more short lock sections.

**Proof `[H]`** (kvmhost, gpud-host on Zink over lavapipe, vrend 0172-0183, three virgl clients, `tests/vrend-wait/run.py --on state`: client A's `glBlendColor` marker stalls vrend's own `glBlendColor` call, made in the middle of A's stream decode, for 1500 ms with no cooperation from the lock (`--mode blind`, the SDK-allocator sleep): before this step (step 1 build) B and C drew **0 / 0** frames in the pause (FAIL); now **839 / 845** (PASS), `lock held at the call=0`.  `--mode release` (the call goes through the wait hooks): 725 / 728.  `--on bind` (a bind that blocks) and `--on alloc --where request`: unchanged, PASS.  `tests/vtest-decode-outside-lock.py` (new): two connections clear one shared framebuffer alternately (claim contention), a third reads it back (red or green, never anything else), a fourth creates and destroys contexts and resources: ~9300 / 9400 / 20500 / 3600 loops in 8 s, every private read-back exact, no renderer error, on the step 1 and the step 2 builds alike.  ThreadSanitizer: `vrend-wait --tsan --on state --mode blind` (baseline of 4 runs): 0 reports outside the baseline, 0 naming the new code; `vtest-decode-outside-lock.py` under TSan (20 s): 3 reports in all, all inside Mesa / lavapipe / libEGL (the context-cleanup `pthread_barrier_init`, the caps fill at start-up, and a `memcpy` of lavapipe's queue thread against the read-back of a texture that the Vulkan fence orders, which TSan cannot see); a `--clients 4 --kind churn` TSan run against the step 1 build differs by one report, `debug_get_option_print_sanity` in Mesa's TGSI sanity check (a benign first-use cache of an environment option made by two shader translations at once).  The existing `tests/vtest-query-poll-shared.py`, `vtest-idle-lock.py`, `vtest-snapshot-proof.py`, `vtest-submit-status.py`, `vtest-host3d-large.py`, `vtest-virgl-import.py` pass on the step 2 build (they need `-DPS5WL_GPUD_HOST3D=1 -DPS5WL_GPUD_TEST_SLOW_GL_FENCE=1`); `tests/vrend-async/run.py` passes (3 of 4 runs; the failing one reported `3 of the first kind used by a draw` at the end of the run on a loaded host).  **Not runnable on this host:** `vtest-virgl-lock-concurrency.py` (stops at its compute-dispatch check on the step before this one too: the marker `slow-native-dispatch-after-detach` is not reached on lavapipe), `vtest-shared-resource.py` / `vtest-retire-proof.py` / `vtest-retirement-proof.py` (they need the RAMMAP in-place build, which is not built here).  `--mode control` of `vrend-wait` no longer has anything to prove for a decode stall (the paused call is no longer under the lock; it says so).

**What is still under the lock and not proven:** every stream whose claim is not `widen` (the in-place / blob / alias / retained-binding cases: the Spotify video path is one), the ctx0 sections (step 3), the fence creation's two short lock sections, and everything PS5-only (the Venus alias admission `virgl_venus_wait_producer`, the lease; compiled by CI only).  **Not on the console.**

## virgl_lock, step 3: the ctx0 lease is gone; host sections run on a context of the thread's own (2026-12-20; vrend patch 0184, `enum virgl_lane`, `virgl_renderer_thread_gl_prepare/bind`, `tests/vrend-wait --no-host-bind-under-lock`)

**What the lease was.**  `virgl_begin()` took `virgl_lock` and bound ctx0, vrend's one process-wide host context, on the calling thread (`virgl_renderer_force_ctx_0`: an EGL bind under the lock; the lock was what kept two threads from binding it, and `virgl_end` unbound it under the lock again).  26 sections used it (resource publication, attach/detach of backings, staging, blob create, unref, scanout, the retire workers, the accept thread's poll, the connection's teardown).  Almost none needs ctx0's own GL objects: they need *a* context in the share group for a `glDelete*` or nothing at all.

**Now** (`virgl_enter_for`): a host section on a connection's owner thread is served by **that connection's own guest context**, which `virgl_prebind` made current before the lock and which stays current (no EGL call at all); a thread without a guest context (a retire worker, the accept thread's poll) has a **context of its own** (vrend 0184: `virgl_renderer_thread_gl_prepare`, a surfaceless context in the share group, made once per thread without the lock; `virgl_renderer_thread_gl_bind` makes it current without the lock; `vrend_renderer_force_ctx_0` uses it instead of ctx0's on a thread that has one); CONTEXT_INIT binds nothing (the new context binds itself in publish).  `virgl_end` unbinds under the lock only in the fallback lane (the helper could not be made: the old lease) or when the thread bound nothing; after a section it binds the thread's context again off the lock if vrend switched elsewhere inside it.  The retire workers run the retire step on the connection's own context, bound before and released after the lock (the owner is idle: they hold its `virgl_owner_lock`).  A context's destroy lends the lock for the bind that frees its remainder, only on a thread that has its own host context (the teardown and the retire workers prepare one first; ctx0's is one for the process and the lock is what serialises binds of it: the first version of the lend let two clients' teardowns bind ctx0 at once, `EGL_BAD_ACCESS`, under TSan; fixed).  `virgl_flush_all_deferred_locked` unbinds before it lets a connection's owner lock go (step 1 left the other connection's context bound on the creating thread for the length of that window).  What still binds under the lock: CONTEXT_INIT's publish (the new context's first bind, once per connection), a context destroy on a thread without a host context of its own, the quiesce ticks, and explicit `virgl_renderer_force_ctx_0` calls in the blob-failure and scanout-export paths.

**Proof `[H]`** (kvmhost, gpud-host on Zink over lavapipe): `tests/vrend-wait/run.py --no-host-bind-under-lock` (the vrend test hook logs every bind of a host-section context after the arm and whether the binding thread held `virgl_lock`; client A does `tex` / `churn` operations that publish, attach and unref resources, the clients exit inside the window): **0 under the lock, 3 off it** (the three teardowns' helper binds), against **14 under the lock** for the mutant that keeps the old lease for every thread (everything else identical, FAIL).  The earlier tests unchanged: `--on state --mode blind` 820 / 817 frames, `--on bind` 883 / 895, `--on alloc --where request` 815 / 814.  `tests/vtest-decode-outside-lock.py` (shared framebuffer, contexts created and destroyed all the time) passes, and three 20 s runs under ThreadSanitizer give no assertion and no report outside Mesa / lavapipe / libEGL and the renderer's start-up (the same set as before this step); the `EGL_BAD_ACCESS` of the first version was found by exactly this run.  `vtest-snapshot-proof.py` (the retire workers), `vtest-idle-lock.py`, `vtest-query-poll-shared.py`, `vtest-submit-status.py`, `vtest-host3d-large.py`, `vtest-virgl-import.py` and `tests/vrend-async/run.py` pass.  **Not exercised on the host:** the in-place (RAMMAP) retire paths (`vtest-retire-proof.py`), `virgl_create_blob` and scanout export under a real Zink/RADV, everything PS5-only; **not on the console**.  Memory: one extra Zink context per thread that serves a host section without a guest context (the retire workers, the accept thread) and per teardown thread (pooled threads keep theirs): a handful, not one per client.

**Correction to step 3 (2026-12-20, found by asking what it costs in memory): the helper contexts leaked.**  As first committed (325b0a8f27, frontend pf295: do not use) every thread that served a host section without a guest context kept a host context of its own for the life of the thread and never gave it back: with pooled threads that come and go with connections, `tests/vtest-decode-outside-lock.py` (4000 connections in 8 s) made **1073** of them, **1.4-2.8 MiB of host RSS each** on Zink over lavapipe (RSS 92 -> 120 MB after ten).  Now (vrend 0184 as amended): a thread **borrows** a surfaceless context from the pool the shader jobs and the interop exports already use (`vrend_borrow_gl_helper`; at most `VREND_BLOCKING_POOL` = 16 kept), only for the length of a retire job, a poll or a connection's teardown, **at most 2 threads at a time** (the others wait for one without the lock), and gives it back (`virgl_renderer_thread_gl_release`, unbinding it first).  The same stress makes **6** pool contexts in all, of which 3 are the shader workers' (`PS5WL_TEST_POOL_LOG`, a host-test hook; the test fails above 12), so the step costs at most 2 contexts, about 1.1-1.8 MiB each on lavapipe (<= ~3.6 MiB), whatever the number of connections.  What a context costs on RADV (command pools, descriptor pools: Zink makes them lazily and these contexts never draw) is **not measured**: no console log of the corrected build exists yet.
## The 0.4-0.8 s draws that are left inside Zink: what the host Zink does at a draw, what native does, and the spans that name it (2026-12-20; Mesa patch 0148)

Question (LauncherPlanOpus): is our host Zink not on the graphics-pipeline-library / fast-link path that native Zink on RADV takes, so that new state combinations compile Vulkan pipelines on the draw?  What the evidence says:
- **We are on that path, and on shader objects too, as native is.**  The console log says `gpud native Zink disk cache screen_ready=1 optimal_keys=1 gpl=1 shader_object=1` (pf285 `logs-9530.log`, 149,796 ms into the pf277 session; the same line starts every session).  `zink_screen.c` enables `have_EXT_graphics_pipeline_library` only with `optimal_keys` and the dynamic-state features, and `have_EXT_shader_object` when `optimal_keys` holds and the driver offers `EXT_attachment_feedback_loop_dynamic_state` (RADV does).  No patch of ours disables either (`deps/mesa/patches`: only the cache profile of 0058 reads `optimal_keys`; `ZINK_DEBUG=noshobj` exists and nobody sets it).  So there is no switch to flip: native Zink 26.2 on a RADV with these extensions runs the same configuration.
- **What a draw can still compile on that path** (`zink_gfx_program_update_optimal`, `zink_get_gfx_pipeline`, Mesa 26.2.0): with shader objects every program starts as a *separable* program (its stages were precompiled by the jobs `glLinkProgram` queues, so the draw only waits for `prog->base.cache_fence`: the `zink_program_wait` spans, 54 in the 1,380 s game session, 556 ms in all); but a *non-default optimal shader key* (anything but `last_vertex_stage`: `clip_halfz`, `push_drawid`, `robust_access`, `point_coord_yinvert`, `coord_replace_bits`, `samples`, `force_dual_color_blend`, `fbfetch_ms`, `shadow_needs_shader_swizzle`), sample shading, a view mask or a generated GS makes the program unusable as shader objects (`zink_can_use_shader_objects` false), and the draw waits for the fence and then builds the **full program synchronously** (`replace_separable_prog` / `zink_create_gfx_program` + `generate_gfx_program_modules_optimal`; "non-default shader variant required with separate shader object program" under `ZINK_DEBUG=perf`).  A pipeline that is not in the program's table is made on the draw too (fast-link of the libraries with an optimized compile queued, or a whole pipeline without libraries).  Which of these the 0.4-0.8 s draws are is **not in the log**: the existing spans name only `zink_program_wait`, `zink_compile_wait`, the maps and `zink_buffer_subdata`, and the 342-552 ms `glDraw` entries have no span inside them.  [INFERENCE] that the shader-object replacement is the cause: it is the one synchronous full compile in the draw path, nothing observed says so yet.  What the log does show for those submits: `radv_cache` miss 36 against hit 24 in the 841 ms one and 12 against 71 in the 630 ms one, i.e. RADV compiling a few dozen shaders while the vrend program binaries hit.
- **Host test: cannot decide it.**  `variants.c` (a GLES 3.0 client that draws one program in plain triangles, alpha blending, point sprites reading `gl_PointCoord`, a 4x multisampled target and a swizzled depth-compare sampler, and times the first draw of each state; kept local) on Zink over llvmpipe (Mesa 25.2.8) shows 90-330 ms for *every* first state, blend included (llvmpipe JITs its own state variants), the same with `ZINK_DEBUG=noshobj`, with `gpl` and with shader objects asked for through drirc: lavapipe shows neither RADV's compile cost nor whether the shader-object path is on, so no number of it says anything about the console.
- **Change: Mesa patch 0148 adds spans, not a behaviour change.**  `vkCreateGfxPipeline`, `vkCreateGfxOutputLib`, `vkCreateGfxInputLib`, `vkCreateGfxLibrary`, `vkCreateGfxLink`, `vkCreateShader` (the Vulkan calls that compile, on the drawing thread only: other threads have no sink), `zink_gfx_replace` (arg = the optimal key, `0x80000000` set when the program could not be used as it was, `0x40000000` for a non-separable one), `zink_gfx_new_prog` (arg 1 = separable) and `zink_gfx_pipeline_new` (arg 1 shader-object program, 2 libraries, 3 whole pipeline).  They appear in the `gpud submit-trace top ... layer=native` lines of the slow submits.  The next console log's slow draws say which of them holds the 0.4-0.8 s: `zink_gfx_replace` with key bits in its arg (the shader-object case: the fix is to precompile the variant, or to keep such programs off shader objects, `ZINK_DEBUG=noshobj` being the switch), `vkCreateGfxLink` / `zink_gfx_pipeline_new` (a pipeline for a state combination: the libraries path), `vkCreateShader` (a shader compiled on the draw), or none of them (the time is elsewhere in `glDraw`: a resource allocation, a wait).
- The probe of the host-test bullet is in the tree as `tests/zink-variants/variants.c` (`gcc variants.c -lEGL -lGLESv2 -lm`; run with `EGL_PLATFORM=surfaceless MESA_LOADER_DRIVER_OVERRIDE=zink LIBGL_ALWAYS_SOFTWARE=1`): "kept local" above was wrong, it was committed with the patch.

## virgl_lock, step 4: the lock hands over to its first waiter instead of waking all of them (2026-12-20; `gpud_fair_lock.h`, `tests/fair-lock.c bench`)

Now that the lock guards short sections (a stream's preamble and epilogue, a publication, the context table, the retire bookkeeping), its cost is the wake-ups.  The ticket lock woke **every** waiter at each unlock (`pthread_cond_broadcast`) to let each compare its ticket: 111 M acquisitions in the collector log, with 3-4 threads queued at the busy moments.  `gpud_fair_lock` is now a queue of per-thread waiter nodes (each with a condition variable of its own, made once per thread): an unlock passes ownership to the first waiter with `held` still set (nobody can overtake it, so a try-lock still succeeds only when nobody is queued) and signals **that waiter only**; a timed waiter (`gpud_fair_timedlock`, FramePacing's) leaves the list in O(1) when its time is out (the table of eight given-up tickets is gone: any number can give up); `gpud_fair_owner` still names the holder, since when and how many wait (the stall sampler reads it).  Same API, same FIFO order, one cache line less to fight over.

**Proof `[H]`** (kvmhost, gcc -O2, `tests/fair-lock.c bench`: N threads each taking the lock 20000 times for a ~1 us section; the ticket+broadcast lock is kept in the test file for the comparison): 2 threads **129 ms -> 37 ms** (27,145 -> 6,327 voluntary context switches); 7 threads **1,415 -> 714 ms** (816,790 -> 139,938); 12 threads **4,330 -> 1,171 ms** (2,740,363 -> 240,155).  `fair-lock.c` (order of 8 queued waiters, exclusion, try-lock refusing behind a queue, a timed waiter giving up and the ones around it served in order, 40 giving up one after another, 6000 timed lockers mixed with untimed ones, the owner/queue length) passes; four mutants are killed: an unlock that does not signal (hang), a LIFO queue (order assert), a timed waiter that leaves its node in the queue (queue-length assert), an unlock that clears `held` before the hand-over (exclusion assert).  Through the whole gpud-host: five drawing clients for 10 s draw 27,189 frames on the step 3 build and 28,566 on this one (the sections are short, so the gain there is small: +5 %); every earlier test (the stall tests `--on state/bind/alloc`, `--no-host-bind-under-lock`, `vtest-decode-outside-lock.py` also under TSan, `vtest-snapshot-proof`, `idle-lock`, `query-poll-shared`, `submit-status`, `host3d-large`, `tests/vrend-async`) passes on it; `vtest-virgl-import.py` failed once in 47 runs on it and 3 in 40 on the step 3 build (a timing flake of that test that predates the step).  **Not on the console.**  A busy console run should show it in the 15 s `virgl-lock acquisitions= wait_us p50/p99` figures (the wait time of the queue) and the voluntary context switches of the gpud threads.

## virgl_lock, what the pf292 console log says is left, and step 5: context creation and teardown binds off the lock; the long-hold line names its stage and the reason (2026-12-20; vrend patch 0185, `virgl_nonwide_why`, `virgl_hold_stage`)

**What the console log says** (collector `logs-9530.log`, the pf233 / frontend pf292 sessions, which carry step 1 but not 2-4).  The 15 s `virgl-lock` line in the last intervals: wait p50 4 us, p99 32-64 us, max 0.9 ms; hold p50 16 us, p95 128 us, **p99 0.25-1 ms, max 1.4-5.4 ms**, busy 8-17 %.  The `gpud lock-hold:` line fires about once a second (5-6 ms holds) with a longest of 187 ms in one session and **one of 1.14 s** (6,231,386 ms).  That one is the slow submit printed beside it: `wide=0 shared_claims=135 lock_lends=47 draws=47/1149 ms slow_draws=3/1147 max_draw_ms=1143`: a stream of the compositor's connection, not `widen` (it shares 135 resources, among them scanout images, which are external aliases), whose one draw took 1.14 s and held the lock for it.  **36 of the 39 slow submits of the log are `wide=0`**: the streams still under the lock after step 2 are the compositor's.  What made that one non-widen is not in the log (the reason is new: see below); the candidates are the classes of `virgl_claim_shared`: a non-Venus external alias (every scanout image: the compositor draws into them), a blob, retained bindings, a retiring resource, a backing with bindings (video).

**What this step adds.**  (1) `gpud lock-hold:` now says the slow-request stage the thread was in when the hold ended (`vrend-submit`, `vrend-fence`, `vrend-context-unbind`, ...) and the running count of **why** streams were not decoded outside the lock (`connection / alias / blob / retained / retiring / backing`, one count per reason of every non-widen stream): the next console log says which class keeps the compositor's streams under the lock, which is the evidence the remaining relaxation needs and which the host cannot give (scanout export, RAMMAP in-place backing and the Mesa interop exist on the console only).  (2) A new connection's first bind of its GL context lends the lock (vrend 0185, `vrend_init_sub_ctx`: the context is private until published; CONTEXT_INIT arms the hook).  (3) A connection's destroy no longer rebinds a context that is current (its teardown owns it: the bind was an EGL call for nothing) and, when it must bind, lends the lock for it.

**Proof `[H]`**: `tests/vrend-wait --no-new-context-bind-under-lock` (the vrend test hook logs every bind after the arm with what it was for and whether the thread held the lock; client A's connection starts and the three clients end inside the window): new-context binds **2, none under the lock**; destroy and destroy-sub binds **9, none under the lock** (3 / 6 under it before: `destroy/held` 3, `destroy-sub/held` 6); the mutant that does not arm the hook in CONTEXT_INIT is killed (`new-context/held` 1).  Context switches by vrend after a lent span (`switch`: 78-125 k in 10 s) are off the lock but for 1.  The stall tests (`--on state --mode blind`, `--on bind`), `vtest-decode-outside-lock.py` also under TSan (no assertion; 5 and 6 reports, all in Mesa / lavapipe / libEGL / start-up), `vtest-snapshot-proof`, `idle-lock`, `query-poll-shared`, `submit-status`, `host3d-large`, `virgl-import` and `tests/vrend-async` pass.  **Not done, with the reason:** the non-widen classes themselves.  Each needs the console-only parts to be proven (a scanout alias needs `virgl_scanout_export` and the Mesa ticket, in-place backing needs the RAMMAP windows: `gpud-host-inplace` needs `build/ps5/session-inputs`, which this host does not have), and the audit of their accessors (`virgl_drop_ref`, the retire proofs, the scanout reaper) shows each already waits for the claim owner flag that every stream, widen or not, sets; the only thing a non-widen stream adds is that vrend's own lends are refused (`virgl_submit_widen` false), so the stall the log shows (a draw state wait or a flush not at a lend point) stays under the lock.  Widening them blind would be a guess on the console's compositor connection; the `because:` counts decide which class to model first.

## The crash of the gl-jobs workers: two links of programs that share a vertex shader compiled it at once (pf292, 2026-12-20; vrend patch 0190, `tests/vrend-async/shared-vs-wire.py`)

The user's crash report for the "crashes to the dashboard": SIGSEGV on thread `vrend-gl-jobs`, a user read of address 0, `rip=0x204a533c1`, kernel line `copyin: vrend-gl-jobs has nonsleeping lock`.  Resolved with the pf292 build (the ELF's base 0x2008c4000 from `vrend_async_worker` = frame `0x200ee0aca`, libgallium's 0x204668000 from `_dispatch_stub_LinkProgram` = frame `0x204dfae50`; the pair is unique): `vrend_async_worker` -> `vrend_async_execute` -> `glLinkProgram` -> `_mesa_LinkProgram` -> `link_program_error` -> `st_link_shader` -> `shader_cache_read_program_metadata` -> `_mesa_glsl_compile_shader` -> `detect_recursion_unlinked` -> `_mesa_ast_to_hir`, the fault on `mov r15,[r13]` with `r13 = shader->ir->head = NULL` (the disassembly of libgallium at that rip).

**Cause.**  Mesa's GLSL disk cache makes `glCompileShader` skip a shader whose source it has seen (`COMPILE_SKIPPED`, `deferring compile of shader` under `MESA_GLSL=cache_info`); the first `glLinkProgram` that needs it compiles it then, which frees and rebuilds `shader->ir`.  vrend programs that share a vertex shader (a vrend shader variant is one GL shader object, attached to every program of it) have their link jobs on the three workers at the same time (0177; every link ran on one thread before), so two threads compile one shader object under each other: the list another thread is building is freed.  Not the binary-cache thread of 57b25f3, not the lock-step borrowing: no frame of them.  [INFERENCE] that the console's guest shares shaders between programs (KDE's Mesa 26.3): the crash needs it and the report does not say.

**Reproduction `[H]`** (kvmhost, gpud-host on Zink over llvmpipe, host Mesa 25.2.8): the GL-level clients of `tests/vrend-async` do not reproduce it (their guest gives every program a vertex shader of its own on the host: 47 of 48 `deferring compile` lines are the vertex shaders, one GL shader object each).  `shared-vs-wire.py` is a raw vtest client (the wire helpers of `vtest-virgl-lock-concurrency.py`): one TGSI vertex shader, 64 fragment shaders, and for each pair BIND_SHADER x2 + `VIRGL_CCMD_LINK_SHADER` in one stream, five rounds of gpud over one shader cache directory (from round 2 the vertex shader is in the cache).  Without the fix: **gpud dies in round 2 or 3** (`ConnectionResetError`, gpud DEAD) or `Error linking program: vertex shader lacks main` in round 4: 1-2 of 5 rounds clean, in 3 of 3 repeats.  With 0190: **5 of 5 rounds clean, in 5 of 5 repeats**.

**Fix (vrend 0190).**  The link job lists the GL ids of its shaders; the worker takes the locks of them (64 stripes by shader id, in ascending order, so two links that share one wait for each other and nothing deadlocks) around the binary load, the link and the save.  Programs that share none do not wait.  ThreadSanitizer (the same stress, `-Db_sanitize=thread`, `setarch -R`): 44 reports, 41 inside Mesa / lavapipe / libEGL (uninstrumented: futex locks it cannot see) and 3 between `virgl_renderer_init` and `make_current_surfaceless` on the workers (`vrend_async_prestart` starts them inside `vrend_renderer_init`; the init thread writes a byte of the global `state` that the worker's 8-byte load covers: ordered by the thread creation for the pointer, a benign overlap, but a thing to move out of init if anything else shows there).  `tests/vrend-async/run.py` and `binary-cache.py` pass.

## virgl_lock, step 6: the per-connection "retained bindings" flag resolves, and a scanout alias is not a reason (2026-12-20; `virgl_retained_prune`, `tests/vtest-retained-bindings.py`)

**What the pf243 console log said** (the first session with the step 5 counters, compositor connection, 20 s in): `streams decoded outside the lock 1269, under it 18859` (**94 % under the lock**), `not outside because: connection 18256, alias 8844, blob 0, retained 126, retiring 0, backing 0`.  So `connection` (the flag `virgl_drop_ref` sets when a shared resource is dropped while the renderer may still reference it and the class cannot be modelled: a scanout alias, a blob, mapped backing) is **97 %** of the streams under the lock, and it was **sticky**: set at the first such drop, never cleared, every later stream of that connection stayed under the lock whatever it touched.  `alias` (a live scanout image in the claim set) is 47 %, overlapping it.  Holds in the sample: 75 ms and 29 ms in `vrend-submit`, 9 ms in `vrend-fence`.

**The change.**  (1) The per-connection flag is now a list of the detached resources (id and generation, 8 entries; a full table keeps the old sticky behaviour): at every claim the list is pruned with `virgl_renderer_resource_may_have_bindings` (the pipe resource's reference count is not 1: an O(1) read; every FB surface, sampler view, vertex buffer ... of every context holds a reference), and a resource nothing references any more clears its `retained_bindings` flag and leaves the list.  The flag of a resource in a claim set is cleared the same way.  While the renderer holds a reference (the stale state may still be used) the stream stays under the lock as before; the only change is that it is no longer held after the references are gone.  (2) A non-Venus external alias is no longer a reason: it is always a shared resource (`virgl_attach_ref` makes it), so it is in the connection's claim set like every shared resource, and the other accessors (`virgl_drop_ref`, the retire proofs, the scanout reaper) wait for the claim's owner flag; what a non-widen stream added was only that vrend's own lends were refused.  **This part is not proven by anything on the host** (no scanout export here); the console log (the `alias` and `connection` counts, the stage of long holds) has to confirm it, and it is one revertable hunk (`virgl_claim_shared`).

**Proof `[H]`** (`tests/vtest-retained-bindings.py`; the unresolved classes cannot be made on this host, so the host-only `PS5WL_TEST_NO_WATCH` makes an ordinary shared framebuffer one, and `PS5WL_TEST_DECODE_LOG` reports per stream of the connection whether it was decoded outside the lock): clear F (o), clear F (o), drop F with its surface object alive (u), destroy the surface (u: the claim is before the decode), clear (**o**: resolved).  The build without the prune gives `oouuu` (killed).  The test and `vtest-decode-outside-lock.py` pass under TSan too (the reports of the run are the Mesa / lavapipe ones as before).  `vrend-wait` stall tests (`--on state --mode blind`, `--where request --kind churn` with `--no-new-context-bind-under-lock --no-host-bind-under-lock`) pass; the raw-vtest set gives the same results as on the step 5 build (7 scripts fail on both, plus `vtest-import`).  **Not on the console; not done:** the fence-creation sections (the 9 ms `vrend-fence` hold), blobs.  The next log's `connection` and `alias` counts must fall to about 0 and `under it` to a small share; if `connection` stays high, the compositor's detached images are still referenced by renderer state at the claims (a surface object nobody destroys), and what the list holds then is the next thing to log.

**Console result of step 6 (launcher pf244, frontend pf303, collector `logs-9530.log`) `[C]`.**  Desktop only (KWin, 20 s): `streams decoded outside the lock 1068, under it 12` (pf243: 129 / 1035), `connection 1, alias 0, retained 11`; 15 s `virgl-lock` windows: hold p99 16-256 us, **max 341 us - 5.0 ms**, busy 0.4-5.5 %; the one `gpud lock-hold:` line of the window was 5.0 ms.  So the compositor's connection is out of the lock.  Once Steam / a game started (steamwebhelper, 1209 s): `outside 6186, under 1561` growing to `9276 / 5666`, `connection` 1476-5580 (alias 0, blob 0): the guest's GL connection (`lkl-gpu`, ctx 0) keeps a retained entry that does not resolve, and its streams are `wide=0` for good: a `slow-submit ctx=0 wall_ms=718 draws=58/201 ms max_draw_ms=195 wide=0` produced holds of **195 ms (vrend-submit) and 516 ms (a hold that closed at the fence stage's lend, i.e. the stream's own span)**.  The step 6 code cannot say why that connection's list does not empty (a table of 8 overflowing for good, or entries that keep a renderer reference: a surface object / sampler view the guest does not destroy); the lock-hold line now carries a second line: marks by class (alias / blob / backing / other), resolved count, table-full count, and the list length, first class and full flag of the stream's connection, and the table is 64 entries.

**Step 7: the table that overflowed `[C]` then `[H]`.**  The pf248 / pf251 sessions (frontend pf307 / pf310, which carry the retained-list line) say what the guest GL connection's list is: `marked: alias 0, blob 0, backing 6204, other 0; resolved 4032; table full 2138 times` (at 4,108 s of the pf248 boot; at 3,346 s: backing 855, resolved 832, table full 17) and the connection `held 0 (first: class 0, full 1)`.  So the class is **mapped / attached backing** (a game's guest-memory-backed GL resources, `backing_attached`/`backing_busy`: the watch cannot model them), nearly all of them do resolve (about 96 % at the first sample), and the 8-entry table (64 in the diagnostic build) overflowed in bursts: the overflow flag has no way back, so after the first burst **every later stream of the connection stayed under the lock**: `outside 150360, under 90614` at 4,108 s of that boot, holds of 5-475 ms.  Fix: the list is a linked list of up to 4096 nodes (a claim of a long list, over 256 entries, prunes every 16th time; freed with the guest context); a full list is still sticky.  `tests/vtest-retained-bindings.py` now also drops 100 shared framebuffers at once (more than the 64 of the previous table) with their surface objects alive, destroys the objects and clears again: the last stream must be outside the lock: **the 64-entry build gives `ouuu` (killed), this one `ouuo`**.  TSan (the test and `vtest-decode-outside-lock.py`), the `vrend-wait` stall tests and the raw-vtest set (same 8 passing) as before.  Not on the console.  Separate things the same log shows and this does not touch: a **475 ms and a 103 ms hold by a thread in no request** (pf248, 3,401 s and 4,108 s; the guest was at 18 GB RSS under memory pressure at the time: the lock-hold line gives no stage for those) and a 4.29 s hold in `vrend-context-unbind` (pf244, 1,398 s), neither explained.

## The Zink draw-time spans on the console, first numbers (pf302 = Mesa 0148; Mesa 0191 adds the key to the pipeline span)

pf302 (launcher pf243, commit 7f62229dcd, 0177/0179/0190 in) over its first ~900 s, desktop and Shadow of the Tomb Raider: no `slow-submit`; the draw-time Zink pieces are small: `vkCreateGfxLibrary` n=1-75 per 15 s window with averages 0.25-4.5 ms, `vkCreateGfxLink` 40-370 us, `vkCreateShader` 6-13 us, `zink_gfx_new_prog` 1-8.5 ms, no `zink_gfx_replace` at all (the shader-object replacement of a non-default key did not occur).  One exception: a `vkCreateGfxLibrary` of **189.75 ms** inside `zink_gfx_pipeline_new` (kind 2, the libraries path) at 850,910 ms, once in 55 library creations: the library of a shader the drawing thread made under `prog->libs->lock` because its key was not one the program's precompile had made, or a cold RADV compile (the span cannot tell which).  Mesa 0191 puts the optimal key (vs bits at bit 2, fs bits at bit 10) and bit 26 (library made on the draw) in the span's arg, so the next such line says whether it is a state combination, which would be fixed by precompiling that key's library at link, or one big shader's compile, which only a warm RADV cache helps.  [INFERENCE] about the 190 ms event; nothing else of this log is.

### The object table lookup of a descriptor write (vkr 0191 / 0192, pf244 heavy SotTR scene)

The Venus main ring spent 90-92 % of a core there (vkUpdateDescriptorSets 1.7-1.8 us, vkAllocateDescriptorSets 1.5 us, together 85-90 % of the ring); 38 % of op 79's PC samples sat in
`vkr_object_table_find`.  The table is the 0148 directory -> leaf -> slot one (still the one the console runs; 0110 and 0148 replaced stock virglrenderer's hash table); a lookup is a directory
load, then the leaf header and the slot, and the decode stalled on each ID of a write in turn.  `tests/venus-ring-bench.c` now reproduces the console's miss cost: `RESN=3000 COLD=1 NATIVE=1`
(the producer clflushes every table line of the IDs an update names; 3000 buffers/views/samplers at random).  Per command (sampled): 0148 as shipped op79 1.25-1.28 us / op77 0.85-0.87; 0191 (a
2048-entry cache of resolved objects in front of the table) 1.28-1.35 / 0.83-0.88, **no gain, dropped**; 0192 0.90-0.94 / 0.75-0.78 (op79 -28 %, op77 -12 %): the IDs of a write are read out of the
stream before the decode and asked for at once (directory loads first, so the misses overlap), a lookup no longer reads the leaf header, and the fields the ring writes on every insert sit on
their own lines.  Measured and left alone: taking object_mutex off the ring's decode (0.04 us an op uncontended on kvmhost; the console's contention is unmeasured, `outer=` of the PC sampler names it),
dropping the seqlock (same line as the ID), a flat per-ID array (IDs are counters that grow by 4.5k a frame, so the range is not bounded).  The prefetches of 0155/0156/0161 cannot be judged here (the
fake driver's handles are not addresses).

**The ring's lock (pf248, `outer=` of the PC samples; 0193).**  The pf248 session (0192 in: op79 1.40-1.74 us, op77 1.40-1.53 us, ring 41-86 % by scene) named what the ring sleeps on:
op79's mutex-wait samples (309) are called from `vkr_object_table_find`, op77's (74) from `vkr_object_table_insert`, op87's (473) from the stream join; the only mutex in the first two is the table's
overflow lock.  A set's block goes to the overflow when its directory entry (block & 8191) is held by live objects of another block; the ID counter sweeps the directory every ~120 frames while every
view, sampler or buffer the game creates as it streams keeps its block's leaf for its lifetime, so the share of sets in the overflow grows with the pinned entries.  Table model on kvmhost
(`/tmp/otb`, ids sweeping, 3 stream workers looking up, 3000 of 8192 entries pinned): insert 58 -> 228-337 ns, update 91 -> 225-297 ns a set, frame 0.94 -> 2.6-3.7 ms; and while any overflow
entry existed every lookup that missed the tree (also the creation of any object, `validate_object_id`) took the mutex.  0193: descriptor sets have their own table (`vkr_context::set_table`;
the churning IDs never meet a long-lived object, which is in `object_table`), and `ovf_dir` counts the overflow entries per directory entry so that a tree miss locks only where one exists.  The ring
bench (`PIN=n`) cannot show it: its set IDs are a fixed range reused every frame, not a counter that grows; the table model is the measurement.  Left open: the stream join (op87) is the
workers' time and the ring waits for it.
