# PS5 Wayland home-screen launcher

**Console recovery:** the coordinator restored a fresh boot and removed both
unsafe managed uploads from the isolated fork experiment. That experiment must
not be repeated automatically. Normal installation does not run that experiment.
The inherited foreground loader still makes the budget call described below.

The installer registers a **PS5 Wayland** icon (`PSWL00001`), writes the bundled
ELF to `/data/ps5wl/bin/ps5wl-compositor.elf`, and stays resident to handle its
loopback browser deep link. The browser is only the trigger: the launch handler
uses websrv's `hbldr` route to start a signed BigApp and replace its entry point
with the compositor. It does not install an unsigned executable title or need
kstuff. It refuses to terminate an existing BigApp; close a running game/app
manually before launching Wayland.

PulseAudio 17.0 is now statically embedded in the compositor ELF. The installer
does not package or autostart a separate audio server. PA and its direct
sceAudioOut sink run as threads in the foreground app; see
[`../deps/pulseaudio/README.md`](../deps/pulseaudio/README.md) for host evidence and
the remaining console acceptance checklist. The older installed-bundle results
below describe historical artifacts, not console verification of this cutover.

The bundle also installs the separate `ps5wl-demo.elf` client and an owned
`/data/ps5wl/autostart.txt` which starts that demo on every compositor launch.
The default is **demo only**, so the interactive window has unambiguous focus.
It runs without a frame limit; normal SHM animation, typing, pointer trails and
fullscreen controls are available without separately launching a client.
Reinstalling replaces this manifest with the bundled demo-only configuration.
For a PS5 guest-desktop session, build the installer with
`DESKTOP_SESSION=1` (e.g.
`./env/run make -C launcher ps5wl-install.elf DESKTOP_SESSION=1 PAYLOAD=/absolute/path/to/ps5wl`).
That build atomically replaces the installer-owned manifest with an **empty**
file, clearing an older demo autostart as well; it retains the demo ELF for
manual native-client checks. The guest's presenter is the only automatic
display client. Omit the flag to retain the normal demo-only installer.
Guest services listen on the same TCP or UDP port on the PS5, with no launcher
port-mapping setting. An enabled guest sshd can be reached on TCP 22 if the
native port is free. Restrict access in the guest or use a trusted network.

For an independent custom GPU test guest, additionally pass `GPU_TEST_ROOT=1`.
This selects `/data/lkl/gputest-root.img` through the PS5 **native** launch
environment, without replacing the user's stock `/data/lkl/root.img`. For a
second isolated image, set `GPU_TEST_ROOT_IMAGE=/data/lkl/gputest2-root.img`
while building the installer; the existing GPU test image stays unchanged.
It is incompatible with `PROFILE_BENCH_ROOT=1`, and the default remains the
stock root. The test image carries a dedicated SSH key and Plasma X11
autologin; keep the private key outside the image and connect only on a trusted
network.

Logging is quiet by default: native PS5 per-input/flip and GPU context-probe
traces are compiled out; state changes, failures, and 15-second summaries
remain. An explicit `GPU_LOG_VERBOSE=1` build enables per-event compositor and
native Mesa diagnostics. For per-client GPUD tracing, rebuild its archive with
`gpu-server/build.py ps5 --host3d --vtest-trace` and seal against that profile.
The VideoOut 15-second flip summary includes `rss_peak_kb` from the
compositor's own `getrusage`, plus the GPUD's live anonymous staging,
host3d mirror SHM, Venus host charge and owned/imported SHM views, direct
staging pool and backing totals. `gpu_mem_rc=-16` means a worker held a
memory-accounting lock, so that sample's zero counters are **unavailable**,
not zero usage; sampling never waits for a GPU worker. Imported SHM views
can alias owned mappings and must not be added to physical usage. It does
not query other processes or issue a memory sysctl.
The native PS5 compositor configures Mesa Zink/RADV's persistent shader cache
before starting gpud, using `/data/ps5wl/cache` (private mode 0700). It checks
the app directory's ownership and writability (it writes nothing: no probe
file, no fsync) and logs `requested` or `refused`; refusal disables the cache
rather than falling back to a writable path outside `/data/ps5wl`. The cache
is Mesa's database type with one part (one index and one data file), capped at
64 MiB: the multi-file type made thousands of small file creates, renames and
unlinks per run on the console's `/data`. The installer leaves a bundled file
alone when the installed file already holds exactly the same bytes
(`launcher/test-install-skip.py` checks the skip path on the host), instead of
rewriting about 66 MB of driver libraries at every run. Native host GL uses
`mesa_glthread=false`: vrend's per-command EGL unbind otherwise waits for
Gallium's GLthread drain while holding the virgl lock. These settings affect
only the native compositor/gpud, not the stock Linux guest. A `requested` log
does not prove reuse: check for actual cache files after the first native GPU
run and reuse across the next session.

Set `PS5WL_MESA_CACHE_NAME` in the compositor environment to use a different
folder under `PS5WL_DATA_ROOT` for a run. An unused name gives a cold cache
without touching `cache`. Names must be 1–64 ASCII letters, digits, dots,
underscores or hyphens, and cannot be `.` or `..`. Invalid names are logged
and fall back to `cache`.

The final no-timeout bundle was installed and automatically exercised on
firmware 10.60: installer PID 85 registered the icon (`rc=0`), its normal
loopback icon handler launched compositor 87, and the installed demo 88
autostarted without another deployment. The demo reached 3509 frames; real
1920x1080 scanout `build/ps5/evidence/final-demo.png` shows its title/text and
checkerboard. `final-{installer,compositor,demo,close}.log` in that directory
record the run. Shipping close helper 89 returned zero for SuspendApp,
owned SIGKILL and KillApp; the BigApp became `0xffffffff`. The demo's Broken
pipe/`failed=1` followed that forced close. `final-processes.log` confirmed
that compositor, demo, trigger and helper were gone; only expected resident
installer 85 remained. The installation is left **not running**, ready for
the user's actual icon/TV/input check. Automated HTTP triggering does not
prove that a human selected the icon or saw the HDMI output.

The refreshed gpud/native-RADV bundle is now installed and accepted on the same
firmware. Resident installer97 registered the icon and installed the no-timeout,
PowerTick/getter-only compositor plus demo and native RADV. Its normal loopback
icon handler launched foreground99 and automatic demo100. Separate untraced
Venus client101 reached600 presents and600 named1920x1080 compositor commits;
after its receipt-owned kill, relaunched client102 reached120. Actual scanout
`build/ps5/evidence/gpu/final-gpu-{demo,venus,venus-relaunch,demo-past-sixty}.png`
was inspected, including the demo still rendering beyond66s. Shipping close103
returned0 throughout its title-checked sequence and left no app/demo/client/
helper. Only installer97 and keepalive86 remain among owned payloads.
`gpu-server/probes/RESULTS.md` records exact final hashes and all run evidence.
The refreshed app is left **not running**, ready for the final human icon/TV
check; the older85/87/88 preflight above is historical.

The GPU-composition cutover preflight subsequently installed resident183 and
the no-timeout Vulkan-default compositor185, bundling native RADV and the real
PulseAudio ELF. The normal loopback icon handler automatically started demo186.
Independent simple-shm187 rendered before and after65.09seconds; Venus188
completed600 presents with validation_error0 and an inspected textured-cube
scanout. Clients were killed by their own logged/rechecked PIDs before close.
Shipping helper189 returned0 from SuspendApp, owned SIGKILL and KillApp, logged
`EXIT 0`, and left no foreground/client/helper. Resident183, PulseAudio168 and
keepalive105 survived. This forced shipping close is not a claim of native
compositor teardown; the bounded E3/E4 runs separately prove clean teardown.
Evidence and exact PNG comparisons:
[`../compositor/GPU-RENDER-RESULTS.md`](../compositor/GPU-RENDER-RESULTS.md).
Physical icon selection, TV/input and speaker confirmation remain human checks.


## Build and install

**Current shared-console rule:** the historical `tools/ps5ctl run` and
`launcher/test.sh` deployment commands below are **not permitted** for console
runs alongside `~/lkl-kernel`. Upload/launch each bundle and the existing
`ps5wl-launch-test.elf` trigger through `python3 ~/lkl-kernel/ps5/console.py
run /absolute/path/to/artifact.elf --name lklfb-unique-name.elf` under the
console owner's run lock. See `../compositor/README.md` (autonomous PS5 console
queue) for the bounded-session and B17 test order; `ps5ctl screenshot` is
read-only and does not deploy a payload.

Run from the repository root. All compilation uses the pinned container/SDK.
The default bundle is the real compositor built at `build/ps5/compositor/ps5wl`
(logs9530). The optional sixty-second launch-only diagnostic deliberately
renders nothing and is selected explicitly with `launcher/test.sh --probe`.

```sh
env/run deps/mesa/build.sh tools
env/run deps/mesa/build.sh ps5
env/run env PS5WL_TEST_SECONDS=0 compositor/build.sh ps5
env/run clients/build.sh ps5
env/run make -C launcher all
tools/ps5ctl run launcher/ps5wl-install.elf
tools/ps5ctl logs --port 9580 --retry 30
```

With the existing jailbreak, elfldr, and Payload Manager already running, the
complete bounded foreground test is one command:

```sh
launcher/test.sh
# Optional launch-only diagnostic instead of rebuilding the compositor:
launcher/test.sh --probe
# Preserve an existing watchdog/VIDEOOUT_ONLY build without rebuilding it:
launcher/test.sh --elf /absolute/path/to/ps5wl-compositor.elf
```

The default command builds the compositor with `PS5WL_TEST_SECONDS=60`, bundles
it as `/data/ps5wl/bin/ps5wl-compositor.elf`, installs the icon, invokes the
same loopback launch handler, and captures launcher plus compositor logs. It
refuses to run while old launcher/uninstaller/probe processes are listed, never
kills console processes, and treats a payload log stream which fails to close
within 75 seconds as a failed bounded test. It leaves the resident installer
available for the final integrated icon/keyboard/mouse session. The `--elf`
mode only bundles the supplied executable: its owner must provide a bounded,
clean-exit watchdog build. It does not discard specialized test configuration.

Wait for `register ... rc=0x0`, `install result=0`, and `ready` in the logs.
Select **PS5 Wayland** on the PS5 home screen. The browser loads a local page,
then the foreground app should take over. Pull compositor logs with:

```sh
tools/ps5ctl logs --port 9530 --retry 30
```

For an automated preflight of the same loopback handler (not evidence that the
home-screen icon was pressed), run `tools/ps5ctl run launcher/ps5wl-launch-test.elf`.
Its HTTP response is logged on 9583. Launcher logs record the foreground child
PID, launch API return value, and any refusal or ptrace/setup error.

To install the actual compositor, stop the existing installer using its
receipt-owned PID (`tools/ps5ctl ps`, then `tools/ps5ctl kill PID`), close the
Wayland app manually, and rebuild with the **absolute** ELF artifact path:

```sh
env/run make -C launcher all PAYLOAD=/absolute/path/to/ps5wl-compositor.elf
tools/ps5ctl run launcher/ps5wl-install.elf
tools/ps5ctl logs --port 9580 --retry 30
# Select PS5 Wayland, then pull compositor logs:
tools/ps5ctl logs --port 9530 --retry 30
```

An installer built with the compositor replaces the diagnostic ELF atomically;
the installed destination and icon stay the same. The bundle embeds the
compositor, `build/ps5/clients/ps5wl-demo.elf` (override with `DEMO=/absolute/path`),
native RADV `libvulkan.so.1`, Mesa Zink's `libgallium-26.2.0.so`, `libEGL.so.1`
and `libGL.so.1` (override each source with `VULKAN_LIBRARY`, `GALLIUM_LIBRARY`,
`EGL_LIBRARY` or `GL_LIBRARY`; `ps5wl-install-desktop.elf` forwards them to its
containerised sub-make and fails, removing its outputs, when an embedded file
differs from the requested one). Pinned libepoxy is statically linked into the
compositor's gpud; its PS5 dispatch loads GL/EGL via absolute
`/data/ps5wl/` paths, and Mesa's GL/EGL/Gallium DSOs carry the matching ELF
RUNPATH for their RADV/Gallium dependencies. The installer stages and renames
each DSO, then the compositor ELF; an incomplete library write cannot replace
the previous payload. Installer logs report every driver's byte count.

Build native Mesa tools and the PS5 driver first using the commands above;
[the Mesa build notes](../deps/mesa/README.md) document the pinned prerequisites.
The installing test modes run these same build prerequisites before clients
and launcher packaging. The isolated `--diagnostic-elf` mode does not run them
or touch the installed driver. Native Vulkan clients and the compositor's
GPUD loader share this RADV path and must use the same driver build. The
probe-only `/data/ps5wl/probe-radv.so.1` is a different asset and is not replaced.

The demo executable is atomically written before its autostart manifest.
Keyboard maps are embedded by the compositor; no external XKB data is needed.
Other clients, including Vulkan clients, are not automatically started.

The icon persists across reboot, but the resident installer does not. After a
reboot, re-establish the jailbreak/elfldr/Payload Manager and run the installer
again before pressing the icon. This project deliberately does **not** edit
Payload Manager config/autoload or replace its payload. No new always-on service
can survive reboot using only those already-running payloads without such a
startup integration.

On an **in-place** upgrade, the earlier installer can remain resident on
loopback port 9581 even after uploading or launching a newer installer ELF.
`tools/ps5ctl run` accepting the upload is not an installation receipt: the
new process refuses the occupied port *before writing any files*, and the old
HTTP handler still launches the unchanged `/data/ps5wl/bin/ps5wl-compositor.elf`.
First let any guest session HALT/RETURN and exit; never kill its compositor
while RAM is donated. Confirm the old installer's exact PID and name in the
Payload Manager process list, stop that installer alone, then launch the
new installer. Before the HTTP foreground request, require a **fresh** launcher
log with `install result=0` and, for a guest desktop,
`autostart=disabled (guest desktop only)`; read back the installed compositor
SHA-256 and the empty (zero-byte) `/data/ps5wl/autostart.txt` over the
console's read-only file route. A stale port-9580 log or upload-success
response alone does not prove deployment.

## Isolated diagnostics without reinstalling

The existing `--elf` mode above is an **installation test**: it replaces the
installed compositor and refuses an existing resident installer. Do not use it
to probe over the final interactive installation.

After an explicit per-run console grant from the integration owner, use the
separate mode for a bounded native diagnostic (body logs9530):

```sh
launcher/test.sh --diagnostic-elf /absolute/path/to/bounded-diagnostic.elf
```

This builds only `ps5wl-launch-diag.elf` through the canonical compiler proxy.
The plain background driver embeds the requested ELF, stages it in a unique
`/data/ps5wl/ps5wl-diagnostic-XXXXXX` file, and invokes the existing foreground-
only `hbldr_launch` path. It removes the staging file after the loader copies
the ELF. `/system_tmp` is intentionally not used for ELF storage: earlier
hardware evidence found its tiny capacity unsuitable for Mesa-sized payloads.
The driver refuses a running BigApp, just as the normal launcher does.

This mode permits the installed resident launcher to remain alive and does not
register/unregister the icon, rewrite compositor/demo/autostart files, rebuild
clients, or signal any console process. The native body must supply its own
bounded `LoadExec("exit",NULL)` lifecycle. For the authorized C1/C2b probes it
must not open VideoOut, fork/rfork/vfork/spawn, or alter process GPU budgets.
Those restrictions belong to the probe artifact; the generic driver does not
claim to enforce arbitrary executable behavior.

Driver logs9586 report the child PID, staging unlink result and final status.
The driver observes disappearance for75 seconds by default; it never kills the
child on timeout. `PS5WL_DIAGNOSTIC_SECONDS` overrides that observation/body-log
capture deadline (for example110 for an explicitly authorized90-second body);
the direct make equivalent is `DIAGNOSTIC_SECONDS=110`. Defaults are unchanged.
The harness captures both body and driver logs, waits for
driver EOF, and requires an explicit successful disappearance result. A closed
log stream alone does not prove the diagnostic's native assertions passed.
Failure requires coordinator-directed cleanup, not automatic retries. The
harness cleans up only its own host log observer and temporary host log.

The VideoOut zero-copy eligibility experiment is a separate executable,
`videoout-zc-probe.elf`. Ordinary builds exclude it by default; frontend
release CI explicitly enables and builds this standalone target, then ships
it as a release artifact. It is never linked into the compositor or run
automatically. After obtaining an explicit console grant, run:

```sh
launcher/test.sh --videoout-zc-probe /absolute/path/to/videoout-zc-probe.elf
```

The path can be omitted when using a local PS5 build; the runner does not
rebuild the probe. HDMI must be set to 3840×2160 (other modes skip). It
compares type-12 direct memory and fd-backed anonymous SHM at tiled mode 0
and linear mode 1 (pitch field 3840 or setter-default 0), using known-good
slot 3/set 0 and candidate slot 4/set 1; indices 0–2 remain untouched.
Each candidate is displayed briefly, flipped back to a
known-good tiled buffer, and unregistered only after a bounded completion.
The 35-second watchdog requests main-thread recovery. If an SDK call wedges
or restoration cannot be confirmed, it leaves the foreground title alive with
its mappings; the driver reports a timeout for coordinator-directed recovery,
not an automatic title exit. Record return codes, flip events and the **visible**
colour order per candidate: red top-left, green top-right, blue bottom-left,
white bottom-right. `GetFlipStatus` cannot establish HDMI colour correctness;
`colour_order=VISUAL_UNVERIFIED` in the native log is not a pass. Note the
colours during each two-second candidate display and enter them into the six
interactive runner prompts after the diagnostic exits. The runner emits
separate `observed_colour_order` log lines marked `source=operator`; without
a terminal, it logs `VISUAL_UNVERIFIED` rather than inventing observations.
The attribute hex bytes are logged for comparison with the native SDK ABI.

## Files and ports

- `/user/app/PSWL00001/sce_sys/{param.json,icon0.png}`: browser icon registration.
- `/data/ps5wl/bin/ps5wl-compositor.elf`: bundled executable.
- `/data/ps5wl/bin/ps5wl-demo.elf`: bundled, separate interactive SHM client.
- `/data/ps5wl/libvulkan.so.1`: bundled native RADV DSO for the compositor GPUD
  loader and same-build native Vulkan clients.
- `/data/ps5wl/{libgallium-26.2.0.so,libEGL.so.1,libGL.so.1}`: the
  pinned hardware GL renderer, Zink on native RADV; all three must match the
  bundled Vulkan driver and are removed by the uninstaller.
- `/data/ps5wl/autostart.txt`: installer-owned demo manifest by default;
  empty in a `DESKTOP_SESSION=1` installer to leave the guest presenter visible.
- `/system_ex/app/PSWL00002/{eboot.bin,sce_sys/param.json}`: unique signed BigApp
  launch container, created on first launch. `eboot.bin` is copied locally from
  `/system_ex/app/NPXS40106/eboot.bin`; no Sony binary is distributed here.
- 9580: pull logs. 9581: HTTP, bound to `127.0.0.1` only. 9582: diagnostic
  foreground payload logs. 9583: optional loopback test payload logs.

For a read-only installation-state check (fixed project paths and mount flags),
run `tools/ps5ctl run launcher/ps5wl-launch-state.elf` and pull logs on 9584.
This diagnostic never remounts or modifies files and exits after ten seconds.

The loader mirrors websrv's read/write remount sequence for `/system_ex` when
creating/removing the unique BigApp container. Like websrv, it does **not** try
to restore a read-only mount: hardware testing found that downgrade/upgrade
cycles were unsafe. It uses kernel credentials, ptrace, and firmware-dependent
signed-entry initialization; this is not a portable retail application.

## Uninstall

Close PS5 Wayland manually. Stop the receipt-owned installer PID first so it
cannot relaunch while its files are being removed. Never kill a system process.

```sh
tools/ps5ctl ps
tools/ps5ctl kill INSTALLER_PID
tools/ps5ctl run launcher/ps5wl-uninstall.elf
tools/ps5ctl logs --port 9580 --retry 30
```

The uninstall payload unregisters `PSWL00001`, removes the icon files, bundled
compositor/demo executables, native `libvulkan.so.1`, autostart manifest and
their `.new` staging files, and removes the unique BigApp launch container.
It removes empty `/data/ps5wl/bin` and `/data/ps5wl` directories; unrelated files are retained and
explicitly logged, not recursively deleted. Remove separately installed runtime
assets using their owning component's uninstall procedure.
Check `uninstall complete rc=0`. After the uninstall payload exits (30-second
log window), remove the Payload Manager uploads owned by this checkout:

```sh
tools/ps5ctl delete ps5wl-install.elf
tools/ps5ctl delete ps5wl-uninstall.elf
# Only if uploaded for preflight:
tools/ps5ctl delete ps5wl-launch-test.elf
tools/ps5ctl delete ps5wl-launch-state.elf
```

Local generated binaries/icon can be removed with `make -C launcher clean`.

## Research and provenance

Payload Manager v0.5.2's [app installer](https://github.com/itsPLK/ps5-payload-manager/blob/v0.5.2/src/app_installer.c)
writes only `sce_sys` metadata/icon under `/user/app/PLDM00001`, resolves
`AppInstallTitleDir` by NID `Wudg3Xe3heE`, and falls back to `AppInstallAll`.
Its [param.json](https://github.com/itsPLK/ps5-payload-manager/blob/v0.5.2/assets/param.json)
sets `applicationCategoryType: 65536` and
`deeplinkUri: http://127.0.0.1:8084/`: the shell opens the browser; this is not
an executable title and does not itself grant a foreground BigApp slot.

websrv's [hbldr.c](https://github.com/ps5-payload-dev/websrv/blob/7748df9d2a43822a5ebfda149f43d4f2696d640b/src/ps5/hbldr.c)
copies the signed NPXS40106 entry, launches it through
`sceSystemServiceLaunchApp`, tracks the SceSysCore child via kqueue, follows exec
with ptrace, initializes the signed process, sets payload credentials/argv/env,
and injects the requested ELF into that process. This is the foreground route;
sending the ELF to elfldr alone starts a separate background payload and does
not establish application focus.

The installer also follows websrv's [sys_init](https://github.com/ps5-payload-dev/websrv/blob/7748df9d2a43822a5ebfda149f43d4f2696d640b/src/ps5/sys.c)
by setting its own authid to `0x4801000000000013` before using the installer and
system launch services. It logs the prior authid and effective UID.

`vendor/{elfldr,pt}.{c,h}`, `hbldr.{c,h}` derive from that pinned websrv revision,
Copyright John Törnblom, GPL-3.0-or-later; see `COPYING`. The local hbldr changes
use project-specific IDs, refuse to kill another app,
bound child-event waiting, log launch stages/results, reject ambiguous parent
names and unexpected child identities, resume intermediate ptrace stops,
fix failed-launch allocations, and provide explicit cleanup.

## Offline launch-crash investigation (2026-10-19)

**Console crash attribution remains unproven.** No console request, reboot,
cleanup helper or commit was made during this investigation. The available
logs have no ptrace stop status or kernel panic backtrace. The observed new
`SceSysCore.elf`99, while the original54 remains, is consistent with a signed
child stalled before exec, not proof that the original system service was
replaced. No compositor readiness was observed.

Compared with successful Oct17 shipping revision `1e1e47a`, commit `58b81ea`
did not change `hbldr.c`, `vendor/{pt,elfldr}.c`, compiler proxies, launcher
optimization flags (`-O2 -g -pthread`), fake-app metadata, or the launch trigger.
It removed the separate PulseAudio installer asset and linked PA into the
compositor. Shipping/current compositor sizes are **11,925,640 / 15,460,624**
bytes (+3,534,984); demo1,179,336 and RADV21,202,376 bytes are unchanged in
the installer logs. RADV's SHA256 is unchanged
(`421c931feb68733def2ccf38930c88cbeafa8367143a4300fe25fbf2943bbca8`).
Removing PA's4,082,648-byte asset makes the total bundled executable/driver
assets548kB smaller, despite the larger foreground ELF. The current compositor
ELF has a rounded mapped span of0x5ac000 bytes; its file size is not a BigApp
memory-budget measurement. Vulkan was already the successful shipping default.

Shipping launch took493ms from HTTP request to injected child185; the launch
API returned8ms later. Current installation took397ms versus374ms shipping;
its launch request followed readiness by11,491ms versus50,544ms shipping.
These are observed timings, not a demonstrated timing regression.
`build/ps5/evidence/audio/listen-20261019T063346-01-t1.log` also stops inside
the same loader with a **169,032-byte** diagnostic, before embedded PA existed.
Large PA/Vulkan payload size is therefore not necessary for this failure.
See that log, `audio/embedded-foreground-20261019-attempt.log`, and
`gpu-render/shipping/{installer.log,artifacts.sha256,launch-before-ps.log}`.

The offline-reproduced defect is in `pt_await_exec`: `PT_LWP_EVENTS` enables
intermediate thread stops, but the old loop called `waitpid` again without
continuing a non-EXEC stop. A stopped tracee cannot reach exec. It now resumes
intermediate stops, preserves non-TRAP signals, handles interrupted waits and
process exit, and leaves the final exec stop held for injection. This explains
a possible pre-exec stall; it does **not** prove the PS5 panic's cause.
The real-host ptrace regression hung until SIGALRM before the fix and passes
afterward. Run `python3 launcher/test-host.py` (Linux host; no console access);
it also checks unique/ambiguous/missing/truncated PS5 process-list fixtures.

`find_pid` previously selected the last matching name. It now refuses multiple
distinct matches rather than guessing between the service and an unexec'd
child; NOTE_CHILD must identify a different positive PID with the expected
parent. Both recorded prelaunch lists had only SceSysCore54, so name ambiguity
is a retry hazard, not established as the cause of either initial failure.
Stage logs now distinguish child attachment, exec, signed initialization,
budget transition and ELF injection.

The inherited `pt_syscall(pid,0x23b,0)` remains a firmware risk: upstream warns
of restart panics, and the `>0x10000000` guard includes10.60. It was also present
in the successful Oct17 launches. It runs after exec and process renaming,
before injection; no log proves it was reached in the crashes. It is deliberately
not removed speculatively because upstream uses it for relative filesystem
access. The separate `elfldr_spawn` budget call is not on this foreground path.
The signed-entry `+58` breakpoint likewise remains firmware-dependent.

Fake-app files survive reboot and are reused if present; the last recorded
state found the copied signed eboot3,788,603 bytes and param.json290 bytes.
There is no post-crash file-content evidence, so corruption/stale app-manager
state cannot be excluded offline. The launch files/metadata were unchanged
since the successes; do not delete/rewrite them or relaunch automatically.
Only separately authorized console evidence can establish firmware recovery
and whether this reproduced deadlock was the actual outage trigger.

## Hardware evidence

The first installer test reached the console on 2026-10-16 and reported
`uid=1`, `firmware=0x10600006` and successful AppInstUtil initialization.
The initial `PS5W00001` registration was rejected by `AppInstallTitleDir`
(`0x80bd000a`). Its digit-containing title prefix and missing websrv authid setup
were corrected before retry; the exact original error cause is not proven.

Corrected installer hardware logs:

```text
started pid=105 uid=1 firmware=0x10600006 mode=install/server
launcher authid previous=0x480000001000000e set_rc=0 effective_uid=0
sceAppInstUtilInitialize rc=0x0
register title=PSWL00001 method=AppInstallTitleDir rc=0x0 bytes=129072
install result=0 errno=32 stable_target=/data/ps5wl/bin/ps5wl-compositor.elf
sceUserServiceInitialize rc=0x0; ready http=127.0.0.1:9581 logs=9580
sceSystemServiceLaunchApp title=PSWL00002 user=437284342 rc=0x19
foreground launch result pid=107 errno=22
```

The positive `LaunchApp` result is application ID `0x19`, not an error code.
The injected foreground diagnostic payload logged its own `pid=107 uid=0`,
`running_bigapp=0x19` once per second. The request came from the automated
loopback test payload, **not** a human pressing the icon. Successful registration
and BigApp injection are proven; visible home-screen presence, actual icon
activation, compositor rendering, and controller focus need the final integrated
interactive session. Stale `errno` values on successful calls are not failures.
The rejected title's two files/directories were removed by a temporary cleanup
payload (all unlink/rmdir results `0`), whose upload/source were then removed.

The first diagnostic returned from `main` at tick 59 but its signed BigApp
process remained in Payload Manager's process list. It was explicitly released
using its known injected PID. The diagnostic now calls `_exit(0)` at 60 seconds;
compositor shutdown must likewise terminate the signed process after releasing
its rendering resources, not merely return from the injected payload thread.

An early implementation tried restoring `/system_ex` read-only after creation.
Subsequent read/write remounts returned success but writes failed `EROFS`; one
further read-only update hung and its receipt-owned uninstall process was
stopped. Those restore/noro experiments were removed. The final implementation
uses websrv's exact read/write remount iovec/options and never downgrades the
system partition. If cleanup still reports `EROFS` on this already-affected
session, reboot/re-establish the jailbreak before rerunning the uninstaller.
The only system-partition additions needing removal are:

```text
/system_ex/app/PSWL00002/eboot.bin
/system_ex/app/PSWL00002/sce_sys/param.json
/system_ex/app/PSWL00002/sce_sys/   (empty directory)
/system_ex/app/PSWL00002/           (empty directory)
```

Do not remove the original `/system_ex/app/NPXS40106` application or alter
system processes to work around a remount failure.

### Historical state before the coordinator's reboot

- `pid=107`, name `ps5wl-launch-probe`: owned signed BigApp diagnostic, originally
  app ID `0x19`. It finished logging tick 59 but remained listed. Payload Manager
  acknowledged SIGKILL, yet a later process-list recheck still listed it. It
  **never opened VideoOut**, so it has no diagnostic-owned VideoOut handle;
  whether its application slot is still foreground was not queried after the
  pause. Do not kill it as a prerequisite for another component's tests.
- `pid=124`, name `ps5wl-uninstall.elf`: owned uninstall process stopped logging
  during a read-only remount operation. Payload Manager acknowledged SIGKILL,
  but the subsequent process-list recheck still listed it. Its old log ring
  continued to answer on 9580. A successful manager kill response was therefore
  not proof that this process exited.
- Last observed `/system_ex` and `/system_ex/app/PSWL00002` mount flags were
  `0x1041` (`MNT_RDONLY` set), type `exfatfs`, source `/dev/ssd0.system_ex`.
  Read/write nmount returned `0` while subsequent unlink returned `EROFS` (`30`).
  Final code was reverted to the exact shipping websrv read/write-only path;
  no further read-only restore attempts are made.
- The two files and two directories listed immediately above remain the known
  system-partition residue. Early uninstall calls successfully unregistered
  `PSWL00001` (`rc=0`) and reported no error removing the user/data-side files.
  A final installer upload/run was accepted immediately before the pause, but
  its install logs were not observed because old pid124 still held 9580. Do
  **not** infer that the icon is presently registered or that its new target is
  installed merely from that upload acknowledgement.

A reboot releases the stuck processes and their kernel/application state; it
does **not** delete the persistent `PSWL00002` files. Re-establish the console's
existing jailbreak/autoloader so elfldr and Payload Manager are serving again.
No Payload Manager startup/config changes were made by this project. Then run
`launcher/test.sh --probe` to install the bounded lifecycle diagnostic first,
or run `ps5wl-uninstall.elf` as documented above if removing the project. The
earlier `_exit` diagnostic change was insufficient: fresh-session evidence and
the source-correct native lifecycle are recorded below.

### Fresh-session revalidation

After the coordinator's reboot, Payload Manager's process list showed neither
old pid107 nor old pid124; fresh elfldr/manager PIDs were82/84. The following
checks record fresh-session file state, shipping rw-only cleanup, the bounded
diagnostic launch, and then the backend's watchdog VIDEOOUT_ONLY build.

Fresh state diagnostic (`pid=86`, exit `0`, ten-second log window) observed:

- Icon metadata/icon and `/user/appmeta/PSWL00001/param.json` absent (`ENOENT`).
- `/data/ps5wl` exists; the compositor destination ELF is absent (`ENOENT`).
- `PSWL00002/eboot.bin` exists, 3,788,603 bytes; its `sce_sys/param.json`
  exists, 290 bytes.
- `/system_ex` is `exfatfs` from `/dev/ssd0.system_ex`, flags `0x1041`.

The shipping rw-only uninstaller then removed both system-container files
(`unlink result=0`) and its directories (`remove BigApp directory rc=0`) without
hanging. Its first overall result was `-1` solely because `/data/ps5wl` contains
other components' files (`ENOTEMPTY`,66), which were deliberately retained.
The uninstaller now logs this expected shared-directory retention without
treating it as an owned-file removal failure; other removal errors still fail.

The foreground diagnostic now also calls `sceKernelGetAppInfo(getpid(),...)`
using Payload Manager v0.5.2 `src/process_mgr.c:19-26,63-66`'s exact natural-
alignment layout, logging its own application ID/title and comparing its ID
with `sceSystemServiceGetAppIdOfRunningBigApp`. This distinguishes a genuine
BigApp execution from a background payload merely observing another BigApp.

Fresh `launcher/test.sh --probe` installed the icon and target with result `0`
and launched resident installer88 and signed diagnostic90. `sceKernelGetAppInfo`
returned own application ID `0x19`, title `PSWL00002`; all 60 one-second ticks
reported `own_app=0x19 running_bigapp=0x19 match=1`. No VideoOut operation ran.
Nevertheless, the old `_exit(0)` did not remove pid90: log capture timed out
with status124 after75 seconds, and Payload Manager's acknowledged SIGKILL
also left90 listed. This reproduces the exit problem independently of both
VideoOut and any read-only remount experiment.

### Native-title lifecycle reference

Native BigApps must ask the application manager to exit after releasing their
resources; raw kernel `_exit` is not the native title shutdown contract:

- [SDL's PS5 platform main, lines12-18](https://github.com/ps5-payload-dev/SDL/blob/release-2.30.x-ps5/src/main/ps5/SDL_ps5_main.c#L12-L18)
  calls `sceSystemServiceLoadExec("exit",0)` after `SDL_main` returns.
- [PS5 RetroArch `7d45412b`, lines704-725](https://github.com/mihawk-99/PS5_RetroArch/blob/7d45412b4bd163f164b07e48e15cdf1d1d2c3892/src/main.cpp#L704-L725)
  explicitly records that kernel `exit(0)` raises SIGSYS for its native title.
  Its return hook releases display state, requests `LoadExec("exit",nullptr)`,
  and waits for asynchronous shell termination on a nonnegative result.
- [PS5_Vulkan `f410e67`, deployment lifecycle](https://github.com/mihawk-99/PS5_Vulkan/blob/f410e67a0241b3e8edcdbcd2a9b285dfc4a412ed/docs/DEPLOYMENT.md)
  and [its `close_title`, lines246-282](https://github.com/mihawk-99/PS5_Vulkan/blob/f410e67a0241b3e8edcdbcd2a9b285dfc4a412ed/payload/ps5vkctl/main.c#L246-L282)
  use `sceLncUtilSuspendApp`, a two-second wait, SIGKILL of matching title
  processes, then `sceLncUtilKillApp`. They verify the running title before
  acting and wait for its application-manager registration to disappear.
- [websrv `7748df9`, `sys_launch_title`, lines375-408](https://github.com/ps5-payload-dev/websrv/blob/7748df9d2a43822a5ebfda149f43d4f2696d640b/src/ps5/sys.c#L375-L408)
  instead uses `sceSystemServiceKillApp(app_id,-1,0,0)` before launching the
  next title. Unlike websrv's general launcher, this project must not close
  arbitrary currently-running titles.

`probe.c` now requests SDL-style `LoadExec("exit",NULL)` after its60 ticks.
`app.h` centralizes the hardware-confirmed app-info layout and cited API
declarations. `ps5wl-close.elf` is a narrowly scoped cleanup helper on log9585:
it refuses anything except running title `PSWL00002`, suspends it, signals only
processes whose app ID and exact title both match, invokes `sceLncUtilKillApp`,
and reports whether the application-manager registration disappeared. A
successful kill API return alone is not proof of PID removal. Build/deploy:

```sh
env/run make -C launcher ps5wl-close.elf
tools/ps5ctl run launcher/ps5wl-close.elf
tools/ps5ctl logs --port 9585 --retry 15
tools/ps5ctl ps
```

The first cleanup run (helper91) was successful: `SuspendApp(0x19)=0`,
`SIGKILL pid90 result=0`, `KillApp(0x19)=0`, then
`title closed; running app_id=0xffffffff`. The following process list contained
neither90 nor91. Installer88 was then killed through its deployment receipt;
the first immediate test invocation correctly refused the not-yet-disappeared
installer, and a later list showed88 absent. No reboot was needed.

The corrected sixty-second diagnostic then passed (`launcher/test.sh --probe`,
status0): installer92 launched probe94 as app `0x2019`, title `PSWL00002`.
All60 ticks matched the running BigApp ID. At952918ms it logged
`diagnostic complete; requesting SDL-style shell exit`; the TCP log stream
closed without a timeout or a returned `LoadExec` error. The subsequent process
list contained no94. This proves the bounded injected BigApp can end through
the shell without a reboot; it does not yet prove VideoOut or interactive input.

The first guarded VideoOut-only compositor run also returned status0 through
`launcher/test.sh --elf .../build/ps5/compositor/ps5wl`: installer96 launched98
as own/foreground app `0x4019`; SYSTEM VideoOut opened `0x4e100100`. The backend
logged899 completed flip events over15 seconds (about59.9Hz), then bounded
teardown: unregister returned `0x80290009`, `VideoOut closed`, waiter join,
`DeleteEqueue rc=0`, `backend released VideoOut flips=899`, and
`VIDEOOUT_ONLY clean teardown`. The log stream closed and the next process list
contained no98. The unregister result is preserved, not presented as success.
This run deliberately had no input devices, renderer, or Wayland clients.

The same installed guarded artifact was then launched again through the
loopback handler and closed while actively flipping: after a three-second
trigger delay, helper102 observed own app `0x6019`, title `PSWL00002`, suspended
it successfully, waited two seconds, sent SIGKILL only to matching pid101,
and called `sceLncUtilKillApp(0x6019)` (`0`). It reported no running BigApp
(`0xffffffff`) and status0. The next process list contained neither101 nor102.
This verifies application-manager kill removes the injected VideoOut process;
raw host SIGKILL alone was not used as the lifecycle test. Installer96 remains
resident for subsequent full-compositor integration; finite trigger payloads
retain logs for30 seconds before exiting. No system process was killed.

For the second run, the backend observer captured142 actual flip events before
termination (last seq142 at1036.642232770s); seq120 reported59.94Hz with displayed
buffer marker120 equal to expected120. This independently confirms the cleanup
helper was invoked during real flipping rather than merely before startup.


## PS5 descriptor compatibility

Every launcher payload uses `cross/bin/prospero-clang`, the repository's PS5
compiler proxy, rather than invoking the SDK compiler directly. The proxy owns
the system-wide descriptor compatibility shim and link wrapping; this Makefile
does not maintain a second list of wrapped symbols. Standard `LDFLAGS` are also
honored. All six payload targets depend on the proxy and Makefile so this
toolchain migration relinks the diagnostic helpers as well as the installer.

Installers run through `env/run` and require LLVM/LLD 23 in the Ubuntu 26.04
Podman build image. `launcher/toolchain.py` checks the compiler, linker, SDK LLVM
configuration, container marker, environment-lock hash and image digest before
linking. Each installer carries a `.toolchain.json` receipt with those values
and the SHA-256 of the image's package inventory. Its `.sha256` lists the ELF,
GPUD source receipt and toolchain receipt. The explicit `-Wl,--build-id=md5`
matches the console-proven 16-byte GNU build ID. `PS5WL_BUILD_ENV=1` alone does
not authorize a host build. `PS5WL_ALLOW_UNPINNED_TOOLCHAIN=1` permits an
exception, recorded as `explicit_unpinned_override`; it does not make that
build equivalent to a container-built installer.

The launcher audit found no `F_DUPFD_CLOEXEC`, `dup3`, `accept4`,
`SOCK_CLOEXEC`, `SOCK_NONBLOCK`, `MSG_CMSG_CLOEXEC`, or `O_CLOEXEC` requests.
Its ordinary files and sockets need no per-call workaround. The imported
loader intentionally uses remote `SYS_socket` with plain `SOCK_DGRAM` and
remote `SYS_dup2` for inherited standard output/error; those ptrace operations
bypass local linker wrappers but do not request any affected flags. Do not
mark those inherited standard descriptors close-on-exec.

## Isolated BigApp fork experiment: console outage

The coordinator-authorized experiment used a temporary diagnostic BigApp with
no VideoOut. Its parent would fork one child for direct-memory queries and an
8MiB allocation/map/release attempt, collect a fixed64-byte result, then ask
the shell to exit. A separately compiled background driver reused existing
`hbldr_launch` against the managed probe ELF, without replacing resident130 or
`/data/ps5wl/bin/ps5wl-compositor.elf`.

The exact final body log in `build/ps5/evidence/bigapp-fork-budget.log` is:

```text
[4432340 ms] ps5wl-fork-budget: fork BigApp parent pid=195 uid=0 euid=0 own_info_rc=0x0 own_app=0xe019 running_bigapp=0xe019
[4432342 ms] ps5wl-fork-budget: single fork returned child=196 errno=0
[4437342 ms] ps5wl-fork-budget: CHILD memory result missing bytes=0 expected=64
```

`bigapp-fork-driver.log` is empty. There is no captured child memory-API result,
wait4 result, or completed `LoadExec` shutdown. The coordinator then reported
no ping and an unreachable Payload Manager. The experiment owner reported its
process-list and prepared cleanup-helper requests both failed with
`Errno113 No route to host`; helper launch was not confirmed. Temporal order is
not proof of which child operation caused the outage.

All Launcher console activity is stopped; no Launcher background puller was
running. The experiment owner restored the original `probe.c` and Makefile,
removed its temporary local fork ELF, and reported a successful rebuild of the
normal probe. Source ownership has returned to Launcher.

At the outage, managed `ps5wl-launch-probe.elf` still contained the temporary
fork body and `ps5wl-launch-fork.elf` was its temporary driver. After recovery,
the coordinator removed both managed uploads and confirmed a fresh boot with
no ps5wl processes. Re-upload the rebuilt normal lifecycle probe before any
future normal probe test. The fork experiment itself must not be repeated.

