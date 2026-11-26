# Run card: stock Venus (exp-stock-venus, uncommitted)

Core: unchanged r51 blob `~/lkl-kernel/build/ps5core-r51-final/lkl-core-ps5.blob`, sha256 `b5cae36abec4cf99080f98793e2084b9295469648c27b57a7e4170426711a066` (lkl_core_abi.h 44c20bdf…, no seal change).
Installer: `~/ps5_wayland/build/wt/exp-stock-venus/launcher/ps5wl-install-desktop.elf`, sha256 `08424605a136bc92f19f22e554a1d8e1ec4e1071b002a925ea68ed899cf74e35`, 66,513,072 B.
Embedded (byte search): compositor 08eb7b30 20,987,872 B; libvulkan 6225221d 21,115,432 B; libgallium 123e95c5 21,995,208 B; libEGL 84ca27b3 466,552 B; libGL 7e082b7e 525,832 B (9580 install sizes must match).
Root image: `/data/lkl/gputest3-root.img` (launcher default GPU_TEST_ROOT=1). R60's `boot failed: -2` was the missing image.
Never run the R60 installer 656b36be or blob 68d3d436 again.

## Procedure (local://run-card-alloc.md §2)
1. Collectors on 9530 and 9580.
2. `python3 ps5/loader_run.py --receipt build/ps5loader-core20/receipt.json --blob build/ps5core-r51-final/lkl-core-ps5.blob --more --session core:2:prepare=1 --collector ack --launch --confirm-launch b3beac1821e62457` (once per boot; the r51 blob).
3. `ps5/console.py run <installer>`; check 9580 sizes match the build's byte-search table.
4. Trigger once: `~/ps5_wayland/launcher/ps5wl-launch-test.elf`. Never re-trigger.

## Where a run stops (9530 lines, in order)
1. `host-disk: selected path=/data/lkl/gputest3-root.img` (image found; R60 stopped before this).
2. `gpud venus render server started (stock render_server_main on a thread, worker=thread)`.
3. `session: BOOT ...` then guest boot lines.
4. First Venus app: no `venus context create refused by the render server`; blobs without refusal lines.
5. `gpud venus render server ended ok=1` only at HALT.

Workload: desktop login, vkcube/vkmark (Venus), then Firefox/Steam as before. GL runs unchanged on the base gpud vrend path.
