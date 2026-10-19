# Embedded PulseAudio on PS5

PulseAudio **17.0** runs as threads inside the foreground `ps5wl` compositor.
A background payload can return successful AudioOut calls without producing
sound; running the mixer and the direct sink in the foreground app is the
required placement. There is no separate PA payload, ring transport, consumer,
elfldr autostart, fork, exec, daemonize or autospawn path.

## Build

Sources are checksum-verified against `../versions.lock.json`: PulseAudio 17.0,
libsndfile 1.2.2 (no external codecs), libltdl 2.4.7 and speexdsp 1.2.1.
Every build and check runs in the pinned container:

```sh
make pulse-host compositor-host
make pulse-test
make pulse-ps5 compositor-ps5 launcher
```

`make compositor-host` and `make compositor-ps5` build their PA dependency first.
`deps/pulseaudio/build.py host|ps5` produces `ps5wl-pulse.pc` in the corresponding
sysroot. It names static PA core/client/common, native protocol, four builtin
module archives and the pinned static dependencies. The compositor links those
archives into its own ELF; no PA DSOs or additional server ELF are deployed.
The PS5 build also retains the real native unix tone client
`build/ps5/pulseaudio/ps5wl-pacat.elf`.

`audio/builtins.c` uses libltdl's existing **preopen** loader, preserving normal
module metadata, version checks and unload paths. Archive keys use sanitized
names ending in `.a`, as required by libtool 2.4.7's loader. The four modules are
`module-ps5-sink`, `module-native-protocol-unix`,
`module-native-protocol-tcp` and `module-suspend-on-idle`. On host the first
module builds upstream `module-null-sink.c` under that builtin name.

The PA `daemon` Meson option enables the core sources, but its daemon directory
and daemon main are **not built**. `audio/embedded.c` creates the PA core directly;
it never invokes the upstream daemon entry point, installs process-global
signal handlers, changes privileges or reads daemon configuration. SIGPIPE is
blocked only on the PA worker and inherited sink threads. Optional integrations
are disabled; speex resampling and the simple database remain enabled.

Common patches provide the static build, builtin discovery, pinned ltdl and an
unsigned CPUID bit-31 mask. The last fixes an actual UBSan signed-shift failure
found by the fully instrumented PA build. PS5 patches retain the measured libc,
identity and native credential fixes. Patch-set
changes regenerate only the checksum-verified generated PA source tree.

## Runtime and ownership

The compositor starts one PA worker with `pthread_create` and immediately
continues Wayland startup. Initialization, module loading, protocol handling
and cleanup all run on that worker. PA's sink has its own IO thread, independent
of GPU fences and the Wayland event loop. Both threads are in the foreground
compositor process.

The listeners are TCP **`0.0.0.0:4713`** and unix
**`/system_tmp/pulse/native`**. State and persistent random machine identity live
in `/data/ps5wl/pulse`; the server and native client share that identity. Both
listeners intentionally allow anonymous access: use a trusted LAN only.
Later LKL guests use `PULSE_SERVER=tcp:10.0.2.2:4713`.

The direct sink renders **S16 stereo, 48 kHz, 256-frame grains**. PA handles
mixing, resampling and software volume; AudioOut hardware volume stays at unity.
Only the sink IO thread calls **Init/Open/SetVolume/Output/Close**. Output supplies
the clock; a positive return of 256 means success. Suspending after three idle
seconds closes the port on the same thread; new playback reopens it. Transient
AudioOut failures are logged and retried on an interruptible timer.

Compositor stop sets an atomic request. A PA mainloop timer checks it at 20 ms
intervals and unloads modules, disconnects streams and removes listeners. The
Wayland thread waits at most 50 ten-millisecond intervals (approximately
500 ms), then detaches a stuck PA worker rather than blocking teardown. Live
PA state is never freed by the Wayland thread. A blocked AudioOut call keeps
its port until the sink IO thread returns and closes it; no cross-thread Close
or cancellation is used. The worker is once-per-process, including after a
deadline. A native `pactl exit` stops embedded audio only, not the compositor.
Normal compositor shutdown stops audio automatically.

On host, set `PULSE_RUNTIME_PATH` to an existing private directory to place the
unix socket at `$PULSE_RUNTIME_PATH/native`; otherwise PA follows its normal
XDG runtime-path rules. TCP stays on 4713; only one test instance should own
that port. The output is an upstream null sink named `ps5`.

## Host evidence and regression checks

```sh
env/run python3 audio/test-host.py
# Isolated prefix: all PA sources and the compositor instrumented, not just tests.
env/run python3 deps/pulseaudio/build.py host --sanitize
env/run env PS5WL_SANITIZE=true compositor/build.sh host
env/run python3 audio/test-host.py --sanitize
```

The harness starts the **actual headless compositor**, checks PA readiness has
the same PID and no child process, and runs real `pactl info` and `paplay` over
both unix and TCP. It then stops the compositor with a continuous native stream
active, requiring exit below one second, a clean worker and a removed unix
socket. Three early-startup stop cycles cover initialization/stop overlap.

`audio/test-audio-lifecycle.c` also loads the **production direct sink** into a
real PA core with an explicitly scripted host AudioOut ABI. It asserts all API
calls use one IO thread and Close never overlaps Output. One run returns from
Output normally; another holds Output through the shutdown deadline, then
releases it and requires exactly one same-thread Close and clean PA cleanup.
This model is not console AudioOut or firmware-safety proof.

The final ASan/UBSan run passed unix/TCP playback and active-stream shutdown in
0.064 s (the normal host build took 0.031 s). The direct-sink fixture observed
normal stop 0.131 s and held-Output stop 0.502 s, then clean same-thread Close.
Logs:

- `build/host/compositor[-sanitize]/acceptance-embedded-audio.log`
- `build/host/compositor[-sanitize]/acceptance-early-stop-{0,1,2}.log`
- `build/host/pulseaudio[-sanitize]/acceptance-direct-lifecycle.log`

## Console acceptance — not run by this change

No console action is part of host verification. A separately authorized,
bounded check must follow `docs/PS5-DEV-GUIDE.md` §5:

1. Require healthy process/ShellUI baselines and no other AudioOut probe or
   old standalone PA instance. Stop any receipt-owned old server gracefully;
   never kill unrelated payloads. Build a compositor with a nonzero safety
   deadline (`PS5WL_TEST_SECONDS=90 compositor/build.sh ps5`) and package that
   exact artifact using the launcher. Do not deploy a separate PA server.
2. Launch the foreground app once. Require successful GPU/Wayland startup and
   `embedded PulseAudio 17.0 ready pid=...` on compositor log port 9530 with the
   compositor PID. There must be no PA child/server payload or elfldr request.
3. Require `pactl info` over TCP, then audible playback for at least 60 seconds
   from a known tone while the same app stays foreground. Require successful
   direct AudioOut Open and increasing `PS5 sink playing direct grains=...`
   counters without API errors. A human must confirm actual speaker output;
   API success is not sound proof.
4. Run the native unix tone client and require successful protocol/SHM
   negotiation (or its explicitly logged copy result) and audible output.
   Native client logs remain on 9640; PA logs are now on 9530, not 9639.
5. Arrange graceful compositor exit with a stream still active. Require
   `audio: embedded PulseAudio exited rc=0`, no shutdown deadline, clean backend
   teardown and LoadExec exit, disappearance of both listeners and no remaining
   PA process. Check healthy process/ShellUI state afterward. Stop further
   actions on any reset, missing log, health failure or AudioOut error.

A passing bounded run does not establish focus/rest behaviour, arbitrary
uptime safety, or the root cause of the historical crashes. Historical ring
results in `probes/audio/RESULTS.md` are not evidence for this new architecture.
